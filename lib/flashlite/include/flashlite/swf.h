// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
namespace flashlite {
struct Tag {
    uint16_t code;
    size_t offset, length;
};
struct Swf {
    uint8_t version = 0;
    double x = 0, y = 0, width = 0, height = 0, fps = 0;
    uint16_t frames = 0;
    std::vector<uint8_t> body;
    std::vector<Tag> tags;
    static Swf parse(std::span<const uint8_t> bytes);
    std::span<const uint8_t> payload(const Tag &t) const {
        if (t.offset > body.size() || t.length > body.size() - t.offset)
            throw std::out_of_range("Invalid SWF tag view");
        return std::span(body).subspan(t.offset, t.length);
    }
};
struct Bitmap {
    uint16_t id = 0, width = 0, height = 0;
    std::vector<uint8_t> rgba;
};
Bitmap decodeLossless(std::span<const uint8_t> payload, bool alpha);
// Uncompressed output is bounded by expectedSize; errors never produce partial assets.
std::vector<uint8_t> inflateZlib(std::span<const uint8_t> bytes, size_t expectedSize);
} // namespace flashlite
