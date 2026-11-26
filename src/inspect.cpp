#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <vector>
#include <zlib.h>
using Bytes = std::vector<unsigned char>;
static uint32_t read(const Bytes &b, size_t p, size_t n) {
    if (p > b.size() || n > b.size() - p)
        throw std::runtime_error("Truncated SWF");
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i)
        v |= uint32_t(b[p + i]) << (8 * i);
    return v;
}
int main(int argc, char **argv) {
    try {
        if (argc != 2) {
            std::cerr << "Usage: swf-inspect movie.swf\n";
            return 2;
        }
        std::ifstream file(argv[1], std::ios::binary);
        if (!file)
            throw std::runtime_error("Cannot open input");
        file.seekg(0, std::ios::end);
        auto length = file.tellg();
        if (length < 8 || length > 256 * 1024 * 1024)
            throw std::runtime_error("Invalid file size (limit 256 MiB)");
        file.seekg(0);
        Bytes b(static_cast<size_t>(length));
        if (!file.read(reinterpret_cast<char *>(b.data()), b.size()))
            throw std::runtime_error("Cannot read input");
        if (b[1] != 'W' || b[2] != 'S')
            throw std::runtime_error("Not a SWF file");
        auto size = read(b, 4, 4);
        if (size < 8 || size > 256 * 1024 * 1024)
            throw std::runtime_error("Invalid expanded size");
        Bytes d;
        if (b[0] == 'C') {
            d.resize(size - 8);
            uLongf n = d.size();
            if (uncompress(d.data(), &n, b.data() + 8, b.size() - 8) != Z_OK || n != d.size())
                throw std::runtime_error("Invalid compressed SWF");
        } else if (b[0] == 'F') {
            if (b.size() != size)
                throw std::runtime_error("SWF size mismatch");
            d.assign(b.begin() + 8, b.end());
        } else
            throw std::runtime_error("Unsupported compression (supports FWS and CWS)");
        auto bits = read(d, 0, 1) & 31;
        if (!bits)
            throw std::runtime_error("Invalid stage rectangle");
        size_t bit = 5;
        auto coordinate = [&]() {
            uint32_t v = 0;
            for (unsigned i = 0; i < bits; ++i, ++bit)
                v |= (uint32_t((read(d, bit / 8, 1) >> (bit % 8)) & 1) << i);
            return int32_t(v << (32 - bits)) >> (32 - bits);
        };
        auto x0 = coordinate(), x1 = coordinate(), y0 = coordinate(), y1 = coordinate();
        size_t p = (bit + 7) / 8;
        std::cout << "SWF version: " << unsigned(b[3]) << "\nStage: " << (x1 - x0) / 20.0 << " x "
                  << (y1 - y0) / 20.0 << "\nFPS: " << read(d, p, 2) / 20.0
                  << "\nTimeline frames: " << read(d, p + 2, 2) << '\n';
        p += 4;
        std::map<unsigned, unsigned> counts;
        bool end = false;
        while (p < d.size()) {
            auto h = read(d, p, 2);
            p += 2;
            auto tag = h >> 6;
            uint32_t n = h & 63;
            if (n == 63) {
                n = read(d, p, 4);
                p += 4;
            }
            if (n > d.size() - p)
                throw std::runtime_error("Tag exceeds file bounds");
            ++counts[tag];
            p += n;
            if (tag == 0) {
                if (n)
                    throw std::runtime_error("Invalid End tag");
                end = true;
                break;
            }
        }
        if (!end)
            throw std::runtime_error("Missing End tag");
        std::cout << "ActionScript: "
                  << ((counts.count(82) || counts.count(72)) ? "3 (AVM2)" : "1/2 or none")
                  << "\nTag ID / count:\n";
        for (auto [tag, count] : counts)
            std::cout << tag << " / " << count << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "Error: " << e.what() << '\n';
        return 1;
    }
}
