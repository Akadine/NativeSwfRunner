#pragma once
#include <QByteArray>
#include <QRectF>
#include <QString>
#include <QTransform>
#include <cstdint>
#include <cstring>
#include <stdexcept>
namespace nsr {
inline void fail(const QString &s) {
    throw std::runtime_error(s.toStdString());
}

/**
 * Decode one run of SWF text using the encoding the file's version declares.
 * SWF 6+ declares UTF-8; earlier files declare a locale-dependent encoding and
 * the reference names Windows-1252 as its default, both for asset names
 * (../RuffleTrace/core/src/display_object/movie_clip.rs:1539) and for AVM1
 * script literals (../RuffleTrace/core/src/avm1/activation.rs:3039), so rabbitkiller's
 * `Sch\xE4del` placement is `Schädel` on the reference rather than the bytes
 * that begin a UTF-8 pair. Windows-1252 agrees with Latin-1 over 0xA0-0xFF
 * but names punctuation, not the C1 controls, across 0x80-0x9F, so that
 * range carries its own table. Version 0 means the reader carries no header
 * version and keeps the modern decoding.
 */
inline QString decodeSwfText(const char *bytes, qsizetype length, int version) {
    if (version == 0 || version >= 6)
        return QString::fromUtf8(bytes, int(length));
    static const uint16_t windows[32] = {
        0x20ac, 0xfffd, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
        0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0xfffd, 0x017d, 0xfffd,
        0xfffd, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
        0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0xfffd, 0x017e, 0x0178
    };
    QString out;
    out.reserve(int(length));
    for (qsizetype index = 0; index < length; ++index) {
        const auto value = uint8_t(bytes[index]);
        if (value >= 0x80 && value <= 0x9f)
            out.append(QChar(windows[value - 0x80]));
        else
            out.append(QChar(value));
    }
    return out;
}

inline QString decodeSwfText(const QByteArray &bytes, int version) {
    return decodeSwfText(bytes.constData(), bytes.size(), version);
}

/** Decode one bounded variable integer while retaining a slice-relative cursor. */
inline uint32_t readVarint(const QByteArray &data, qsizetype base, qsizetype &pos,
                           unsigned width = 30) {
    uint32_t value = 0;
    for (unsigned index = 0; index < 5; ++index) {
        if (pos < 0 || pos >= data.size() - base)
            fail("Truncated binary data at byte " + QString::number(pos));
        const auto byte = uint8_t(data[base + pos++]);
        if (index == 4 && (byte & (width == 30 ? 0xfc : 0xf0)))
            fail("Oversized variable integer at byte " + QString::number(pos - 1));
        value |= uint32_t(byte & 127) << (7 * index);
        if (!(byte & 128))
            return value;
    }
    fail("Invalid variable integer");
    return 0;
}

struct Reader {
    QByteArray data;
    qsizetype pos = 0;
    qsizetype base = 0;
    unsigned bit = 0;
    /** The file's SWF version, which selects the text encoding; 0 keeps UTF-8. */
    int version = 0;
    /** Create a reader at a backing-array offset while keeping pos slice-relative. */
    explicit Reader(QByteArray d, qsizetype baseOffset = 0)
        : data(std::move(d)), base(baseOffset) {
        if (base < 0 || base > data.size())
            fail("Invalid binary reader offset");
    }
    qsizetype remaining() const {
        return data.size() - base - pos;
    }
    void need(qsizetype n) const {
        if (n < 0 || n > remaining())
            fail("Truncated binary data at byte " + QString::number(pos));
    }
    uint8_t u8() {
        need(1);
        return uint8_t(data[base + pos++]);
    }
    uint16_t u16() {
        auto a = u8();
        return a | (uint16_t(u8()) << 8);
    }
    uint32_t u32() {
        auto a = u16();
        return a | (uint32_t(u16()) << 16);
    }
    QByteArray take(qsizetype n) {
        need(n);
        auto d = data.mid(base + pos, n);
        pos += n;
        return d;
    }
    uint32_t var(unsigned width = 30) {
        return readVarint(data, base, pos, width);
    }
    uint32_t count() {
        auto n = var();
        if (n > 1000000 || n > uint32_t(remaining() + 1))
            fail("Unreasonable ABC count");
        return n;
    }
    double f64() {
        uint64_t v = u32();
        v |= uint64_t(u32()) << 32;
        double d;
        std::memcpy(&d, &v, 8);
        return d;
    }
    QString string() {
        auto n = var();
        return decodeSwfText(take(n), version);
    }
    QString cstring() {
        auto end = data.indexOf('\0', base + pos);
        if (end < 0)
            fail("Unterminated string");
        auto s = decodeSwfText(take(end - base - pos), version);
        u8();
        return s;
    }
    uint32_t ub(unsigned n) {
        if (n > 32)
            fail("Invalid bit width");
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i) {
            need(1);
            // SWF bit fields are big-endian bit order: first bit read is the high bit.
            v = (v << 1) | ((uint8_t(data[base + pos]) >> (7 - bit)) & 1);
            if (++bit == 8) {
                bit = 0;
                ++pos;
            }
        }
        return v;
    }
    int32_t sb(unsigned n) {
        if (!n)
            return 0;
        auto v = ub(n);
        if (n < 32 && (v & (1u << (n - 1))))
            v |= (~uint32_t(0) << n);
        return int32_t(v);
    }
    void align() {
        if (bit) {
            ++pos;
            bit = 0;
        }
    }
    QRectF rect() {
        auto n = ub(5);
        auto x0 = sb(n), x1 = sb(n), y0 = sb(n), y1 = sb(n);
        align();
        if (x1 < x0 || y1 < y0)
            fail("Invalid SWF rectangle");
        return {x0 / 20., y0 / 20., (int64_t(x1) - x0) / 20., (int64_t(y1) - y0) / 20.};
    }
    /**
     * Decode an SWF MATRIX: ScaleX, ScaleY, RotateSkew0 and RotateSkew1 as 16.16
     * fixed point under two shared bit widths, then the translate pair in twips.
     * The skew fields already hold matrix coefficients, not angles, so no
     * trigonometry belongs at decode time: authoring tools write the composed
     * terms into them and a rotation shows up as ScaleX = ScaleY = cos with the
     * two skew fields carrying +/- sin. The two layouts agree by axis rather than
     * by matrix row: QTransform names its coefficients xx, xy, yx, yy, while SWF
     * writes ScaleX (x-to-x), ScaleY (y-to-y), RotateSkew0 (x-to-y) and
     * RotateSkew1 (y-to-x), so the fields map straight through in file order.
     */
    QTransform matrix() {
        double xx = 1, yy = 1, xy = 0, yx = 0;
        if (ub(1)) {
            auto n = ub(5);
            xx = sb(n) / 65536.;
            yy = sb(n) / 65536.;
        }
        if (ub(1)) {
            auto n = ub(5);
            xy = sb(n) / 65536.;
            yx = sb(n) / 65536.;
        }
        auto n = ub(5);
        auto x = sb(n), y = sb(n);
        align();
        return {xx, xy, yx, yy, x / 20., y / 20.};
    }
};

/**
 * Read ABC variable-length operands without copying method code. The backing
 * bytes must outlive the reader; interpreter method bodies satisfy that rule.
 */
struct VarintReader {
    const QByteArray &data;
    qsizetype base = 0;
    qsizetype pos = 0;

    explicit VarintReader(const QByteArray &bytes, qsizetype baseOffset = 0)
        : data(bytes), base(baseOffset) {
        if (base < 0 || base > data.size())
            fail("Invalid binary reader offset");
    }
    VarintReader(QByteArray &&, qsizetype = 0) = delete;

    /** Read one bounded U30 or U32 operand, preserving a relative cursor. */
    uint32_t var(unsigned width = 30) {
        return readVarint(data, base, pos, width);
    }
};
} // namespace nsr
