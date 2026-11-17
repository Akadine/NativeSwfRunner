// SPDX-License-Identifier: LGPL-3.0-or-later
#include "streams.h"
#include <flashlite/swf.h>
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
    if (size_t(got) != expected || filter->sgetc() != std::char_traits<char>::eof())
        throw std::runtime_error("Expanded SWF length mismatch");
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
    if (size < 12 || size > maxSize)
        throw std::runtime_error("Invalid declared SWF size (limit 256 MiB)");
    Swf s;
    s.version = bytes[3];
    if (bytes[0] == 'F') {
        if (bytes.size() < size)
            throw std::runtime_error("SWF length mismatch");
        // The declared file length bounds the SWF. Some producers append
        // unrelated bytes after an FWS movie; those bytes are outside the
        // container and must not be parsed as additional tags.
        s.body.assign(bytes.begin() + 8, bytes.begin() + size);
    } else if (bytes[0] == 'C' || bytes[0] == 'Z')
        s.body = decode(bytes.subspan(8), size - 8, bytes[0] == 'Z');
    else
        throw std::runtime_error("Unknown SWF compression");
    bytes = s.body;
    size_t bit = 0;
    auto ub = [&](unsigned n) {
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i, ++bit) {
            if (bit / 8 >= bytes.size())
                throw std::runtime_error("Truncated rectangle");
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
    s.fps = read(pos, 2) / 256.;
    s.frames = read(pos + 2, 2);
    pos += 4;
    if (s.fps <= 0 || !s.frames)
        throw std::runtime_error("Invalid SWF frame rate or count");
    bool end = false;
    while (pos < bytes.size()) {
        if (s.tags.size() >= 1000000)
            throw std::runtime_error("Too many SWF tags");
        auto h = read(pos, 2);
        pos += 2;
        uint32_t length = h & 63;
        uint16_t code = h >> 6;
        if (length == 63) {
            length = read(pos, 4);
            pos += 4;
        }
        if (length > bytes.size() - pos)
            throw std::runtime_error("Tag exceeds SWF bounds");
        s.tags.push_back({code, pos, length});
        pos += length;
        if (!code) {
            if (length)
                throw std::runtime_error("Invalid End tag");
            end = true;
            break;
        }
    }
    if (!end)
        throw std::runtime_error("Missing SWF End tag");
    return s;
}
} // namespace flashlite
