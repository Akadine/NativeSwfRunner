/**************************************************************************
    Lightspark, a free flash player implementation

    Copyright (C) 2008-2013  Alessandro Pignotti (a.pignotti@sssup.it)

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU Lesser General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Lesser General Public License for more details.

    You should have received a copy of the GNU Lesser General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
**************************************************************************/

// Adapted from DefineBitsLosslessTag for FlashLite, 2026-11-03.
// Removed Flash runtime objects; fixed RGB15 row sizing; added bounds checks.
#include <algorithm>
#include <flashlite/swf.h>
#include <stdexcept>
namespace flashlite {
Bitmap decodeLossless(std::span<const uint8_t> payload, bool alpha) {
    size_t pos = 0;
    auto u8 = [&]() {
        if (pos >= payload.size())
            throw std::runtime_error("Truncated lossless bitmap");
        return payload[pos++];
    };
    auto u16 = [&]() {
        auto lo = u8();
        return uint16_t(lo | (uint16_t(u8()) << 8));
    };
    Bitmap bitmap;
    bitmap.id = u16();
    auto format = u8();
    bitmap.width = u16();
    bitmap.height = u16();
    size_t pixels = size_t(bitmap.width) * bitmap.height;
    if (!pixels || pixels > 16000000)
        throw std::runtime_error("Invalid lossless bitmap dimensions");
    if (format != 3 && format != 4 && format != 5)
        throw std::runtime_error("Unsupported lossless bitmap format");
    if (alpha && format == 4)
        throw std::runtime_error("RGB15 is not valid in DefineBitsLossless2");
    unsigned colors = format == 3 ? unsigned(u8()) + 1 : 0;
    unsigned paletteBpp = alpha ? 4 : 3;
    size_t stride = (size_t(bitmap.width) * (format == 3   ? 1
                                             : format == 4 ? 2
                                                           : 4) +
                     3) &
                    ~size_t(3);
    size_t paletteSize = colors * paletteBpp;
    auto data = inflateZlib(payload.subspan(pos), paletteSize + stride * bitmap.height);
    bitmap.rgba.resize(pixels * 4);
    for (size_t y = 0; y < bitmap.height; ++y)
        for (size_t x = 0; x < bitmap.width; ++x) {
            unsigned r = 0, g = 0, b = 0, a = 255;
            auto offset = paletteSize + y * stride;
            if (format == 3) {
                auto index = data[offset + x];
                if (index >= colors)
                    throw std::runtime_error("Bitmap palette index out of range");
                auto at = size_t(index) * paletteBpp;
                r = data[at];
                g = data[at + 1];
                b = data[at + 2];
                if (alpha)
                    a = data[at + 3];
            } else if (format == 4) {
                auto at = offset + x * 2;
                unsigned pixel = (unsigned(data[at]) << 8) | data[at + 1];
                r = ((pixel >> 10) & 31) * 255 / 31;
                g = ((pixel >> 5) & 31) * 255 / 31;
                b = (pixel & 31) * 255 / 31;
            } else {
                auto at = offset + x * 4;
                r = data[at + 1];
                g = data[at + 2];
                b = data[at + 3];
                if (alpha) {
                    a = data[at];
                    if (a) {
                        r = std::min(255u, (r * 255 + a / 2) / a);
                        g = std::min(255u, (g * 255 + a / 2) / a);
                        b = std::min(255u, (b * 255 + a / 2) / a);
                    } else
                        r = g = b = 0;
                }
            }
            auto at = (y * bitmap.width + x) * 4;
            bitmap.rgba[at] = r;
            bitmap.rgba[at + 1] = g;
            bitmap.rgba[at + 2] = b;
            bitmap.rgba[at + 3] = a;
        }
    return bitmap;
}
} // namespace flashlite
