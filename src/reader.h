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
struct Reader {
    QByteArray data;
    qsizetype pos = 0;
    unsigned bit = 0;
    explicit Reader(QByteArray d) : data(std::move(d)) {}
    qsizetype remaining() const {
        return data.size() - pos;
    }
    void need(qsizetype n) const {
        if (n < 0 || n > remaining())
            fail("Truncated binary data at byte " + QString::number(pos));
    }
    uint8_t u8() {
        need(1);
        return uint8_t(data[pos++]);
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
        auto d = data.mid(pos, n);
        pos += n;
        return d;
    }
    uint32_t var(unsigned width = 30) {
        uint32_t v = 0;
        for (unsigned i = 0; i < 5; ++i) {
            auto b = u8();
            if (i == 4 && (b & (width == 30 ? 0xfc : 0xf0)))
                fail("Oversized variable integer at byte " + QString::number(pos - 1));
            v |= uint32_t(b & 127) << (7 * i);
            if (!(b & 128))
                return v;
        }
        fail("Invalid variable integer");
        return 0;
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
        return QString::fromUtf8(take(n));
    }
    QString cstring() {
        auto end = data.indexOf('\0', pos);
        if (end < 0)
            fail("Unterminated string");
        auto s = QString::fromUtf8(take(end - pos));
        u8();
        return s;
    }
    uint32_t ub(unsigned n) {
        if (n > 32)
            fail("Invalid bit width");
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i) {
            need(1);
            v = (v << 1) | ((uint8_t(data[pos]) >> (7 - bit)) & 1);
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
    QTransform matrix() {
        double a = 1, d = 1, b = 0, c = 0;
        if (ub(1)) {
            auto n = ub(5);
            a = sb(n) / 65536.;
            d = sb(n) / 65536.;
        }
        if (ub(1)) {
            auto n = ub(5);
            b = sb(n) / 65536.;
            c = sb(n) / 65536.;
        }
        auto n = ub(5);
        auto x = sb(n), y = sb(n);
        align();
        return {a, b, c, d, x / 20., y / 20.};
    }
};
} // namespace nsr
