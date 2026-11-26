// SPDX-License-Identifier: LGPL-3.0-or-later
#include "streams.h"
#include <flashlite/swf.h>
#include <algorithm>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
namespace flashlite {
static constexpr size_t maxSize = 256 * 1024 * 1024;
static std::vector<uint8_t> decode(std::span<const uint8_t> bytes, size_t expected, bool lzma) {
    if (expected > maxSize || !expected)
        throw std::runtime_error("Invalid expanded SWF size");
    std::string packed(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    std::stringbuf input(packed);
    std::unique_ptr<std::streambuf> filter;
    if (lzma)
        filter = std::make_unique<detail::liblzma_filter>(&input);
    else
        filter = std::make_unique<detail::zlib_filter>(&input);
    std::vector<uint8_t> out(expected);
    auto got = filter->sgetn(reinterpret_cast<char *>(out.data()), expected);
    if (lzma) {
        if (size_t(got) != expected || filter->sgetc() != std::char_traits<char>::eof())
            throw std::runtime_error("Expanded SWF length mismatch");
    } else {
        // The reference inflates lazily and keeps whatever the deflate stream
        // produced before truncation (its tag decoder then degrades at the
        // first incomplete tag), so a short zlib body is accepted as a
        // partial movie while LZMA failures stay hard.
        out.resize(size_t(got));
    }
    return out;
}
std::vector<uint8_t> inflateZlib(std::span<const uint8_t> bytes, size_t expected) {
    return decode(bytes, expected, false);
}
Swf Swf::parse(std::span<const uint8_t> bytes) {
    if (bytes.size() < 8 || bytes.size() > maxSize || bytes[1] != 'W' || bytes[2] != 'S')
        throw std::runtime_error("Invalid SWF header");
    auto read = [&](size_t p, unsigned n) -> uint32_t {
        if (p > bytes.size() || n > bytes.size() - p)
            throw std::runtime_error("Truncated SWF");
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i)
            v |= uint32_t(bytes[p + i]) << (8 * i);
        return v;
    };
    auto size = read(4, 4);
    if (size < 12)
        throw std::runtime_error("Invalid declared SWF size");
    Swf s;
    s.version = bytes[3];
    if (bytes[0] == 'F') {
        // The reference reads tags from the actual stream and treats the
        // declared file length as advisory (../RuffleTrace/swf/src/read.rs),
        // so a short FWS file keeps the bytes present and an oversized
        // declaration allocates nothing; only the compressed expansion
        // stays bounded by the 256 MiB limit.
        auto bodyEnd = std::min<size_t>(size, bytes.size());
        s.body.assign(bytes.begin() + 8, bytes.begin() + bodyEnd);
    } else if (bytes[0] == 'C' || bytes[0] == 'Z') {
        if (size > maxSize)
            throw std::runtime_error("Invalid declared SWF size (limit 256 MiB)");
        s.body = decode(bytes.subspan(8), size - 8, bytes[0] == 'Z');
    } else
        throw std::runtime_error("Unknown SWF compression");
    bytes = s.body;
    size_t bit = 0;
    auto ub = [&](unsigned n) {
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i, ++bit) {
            if (bit / 8 >= bytes.size())
                throw std::runtime_error("Truncated rectangle");
            // SWF bit fields are big-endian bit order: the first bit read is the
            // high bit of the first byte (the reference reader's read_bit).
            v = (v << 1) | ((bytes[bit / 8] >> (7 - bit % 8)) & 1);
        }
        return v;
    };
    auto sb = [&](unsigned n) {
        auto v = ub(n);
        if (n && (v & (1u << (n - 1))))
            v |= ~uint32_t(0) << n;
        return int32_t(v);
    };
    auto n = ub(5);
    auto x0 = sb(n), x1 = sb(n), y0 = sb(n), y1 = sb(n);
    if (x1 <= x0 || y1 <= y0)
        throw std::runtime_error("Empty or invalid SWF stage");
    s.x = x0 / 20.;
    s.y = y0 / 20.;
    s.width = (int64_t(x1) - x0) / 20.;
    s.height = (int64_t(y1) - y0) / 20.;
    size_t pos = (bit + 7) / 8;
    // The header frame rate is a fixed 8.8 number: docs/swf-spec-19.txt:6178-6181 says
    // one byte is ignored (0x0C00 -> 12 fps), and the reference reader agrees via
    // read_fixed8 (../RuffleTrace/swf/src/read.rs:137). The fixture generator writes
    // fps << 8, so both engines land on the same frame clock.
    s.fps = read(pos, 2) / 256.;
    s.frames = read(pos + 2, 2);
    pos += 4;
    if (s.fps <= 0 || !s.frames)
        throw std::runtime_error("Invalid SWF frame rate or count");
    bool end = false;
    while (pos < bytes.size()) {
        if (s.tags.size() >= 1000000)
            throw std::runtime_error("Too many SWF tags");
        // The reference's decode_tags stops at a truncated tag header or
        // extended-length field and keeps the decoded prefix
        // (../RuffleTrace/core/src/tag_utils.rs:74-88), so container-level
        // truncation degrades instead of throwing.
        if (2 > bytes.size() - pos)
            break;
        auto h = read(pos, 2);
        pos += 2;
        uint32_t length = h & 63;
        uint16_t code = h >> 6;
        if (length == 63) {
            if (4 > bytes.size() - pos)
                break;
            length = read(pos, 4);
            pos += 4;
        }
        if (length > bytes.size() - pos)
            break;
        s.tags.push_back({code, pos, length});
        pos += length;
        if (!code) {
            if (length)
                throw std::runtime_error("Invalid End tag");
            end = true;
            break;
        }
    }
    // The reference never requires an End tag: decode_tags simply stops at
    // input exhaustion (tag_utils.rs:74-88), so a body ending exactly at a
    // tag boundary still loads with the tags decoded so far.
    return s;
}
} // namespace flashlite
