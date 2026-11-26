#include <filesystem>
#include <string_view>
#include <flashlite/swf.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
static std::vector<uint8_t> bytes(const std::filesystem::path &p) {
    std::ifstream f(p, std::ios::binary);
    if (!f)
        throw std::runtime_error("Cannot open fixture");
    return {std::istreambuf_iterator<char>(f), {}};
}
static void check(bool v, const char *s) {
    if (!v)
        throw std::runtime_error(s);
}
int main(int argc, char **argv) {
    try {
        if (argc != 2)
            return 2;
        std::filesystem::path dir(argv[1]);
        std::vector<uint8_t> reference;
        for (auto name : {"square-F.swf", "square-C.swf", "square-Z.swf"}) {
            auto data = bytes(dir / name);
            auto swf = flashlite::Swf::parse(data);
            check(swf.width == 650 && swf.height == 550 && swf.fps == 30 && swf.frames == 1,
                  "Header mismatch");
            check(swf.tags.size() == 5, "Tag count mismatch");
            if (reference.empty())
                reference = swf.body;
            else
                check(reference == swf.body, "Compression formats decode differently");
            // The reference loads any input whose decoded stage header
            // survives; tag-level truncation degrades to the decoded prefix
            // (../RuffleTrace/core/src/tag_utils.rs:74-88). For the FWS
            // container the stage offset is computable from the RECT width.
            if (name == std::string_view("square-F.swf")) {
                unsigned rectBits = data[8] >> 3;
                size_t stageEnd = 8 + (5 + 4 * rectBits + 7) / 8 + 4;
                for (size_t n = 0; n < data.size(); ++n) {
                    bool rejected = false;
                    try {
                        flashlite::Swf::parse(std::span(data).first(n));
                    } catch (const std::exception &) {
                        rejected = true;
                    }
                    check(rejected == (n < stageEnd),
                          "FWS prefix result diverged from the reference stage rule");
                }
            } else {
                // Compressed prefixes decode partially, so acceptance only
                // has to preserve the stage the full movie declared.
                for (size_t n = 0; n < data.size(); ++n) {
                    try {
                        auto swf = flashlite::Swf::parse(std::span(data).first(n));
                        check(swf.width == 650 && swf.height == 550 && swf.fps == 30 &&
                                  swf.frames == 1,
                              "Truncated compressed input produced a wrong stage");
                    } catch (const std::exception &) {
                    }
                }
            }
        }
        auto trailing = flashlite::Swf::parse(bytes(dir / "trailing-fws-demo.swf"));
        check(trailing.body == reference && trailing.tags.size() == 5,
              "Bytes beyond the declared FWS length were treated as movie data");
        for (auto name : {"truncated.swf", "truncated-fws.swf", "truncated-zws.swf", "oversize.swf",
                          "resource-limit-demo.swf"}) {
            bool rejected = false;
            try {
                flashlite::Swf::parse(bytes(dir / name));
            } catch (const std::exception &) {
                rejected = true;
            }
            // The reference keeps decoding past truncated containers unless
            // the LZMA expansion itself fails or the stage header is absent
            // (../RuffleTrace/core/src/tag_utils.rs:74-88).
            const bool expectedRejected =
                name == std::string_view("truncated-zws.swf") || name == std::string_view("oversize.swf");
            check(rejected == expectedRejected, "Invalid fixture result diverged from the reference");
        }
        // Deterministic malformed-body mutations. Keep the declared size fixed
        // so this checks parser behavior without needlessly allocating huge buffers.
        for (auto name : {"square-F.swf", "square-C.swf", "square-Z.swf"}) {
            auto original = bytes(dir / name);
            for (size_t i = 8; i < original.size(); ++i)
                for (uint8_t mask : {uint8_t(1), uint8_t(128), uint8_t(255)}) {
                    auto changed = original;
                    changed[i] ^= mask;
                    try {
                        auto parsed = flashlite::Swf::parse(changed);
                        for (auto &tag : parsed.tags)
                            parsed.payload(tag);
                    } catch (const std::exception &) {
                    }
                }
        }
        auto palette = flashlite::decodeLossless(bytes(dir / "palette.bin"), false);
        check(palette.rgba == std::vector<uint8_t>({55, 201, 235, 255}),
              "Padded palette decode mismatch");
        auto rgb15 = flashlite::decodeLossless(bytes(dir / "rgb15.bin"), false);
        check(rgb15.rgba == std::vector<uint8_t>({255, 0, 0, 255}), "RGB15 decode mismatch");
        auto argb = flashlite::decodeLossless(bytes(dir / "argb.bin"), true);
        check(argb.rgba == std::vector<uint8_t>({255, 0, 0, 128}),
              "Premultiplied alpha decode mismatch");
        bool badPalette = false;
        try {
            flashlite::decodeLossless(bytes(dir / "badpalette.bin"), false);
        } catch (...) {
            badPalette = true;
        }
        check(badPalette, "Invalid palette index accepted");
        auto unknown = flashlite::Swf::parse(bytes(dir / "unsupported.swf"));
        check(unknown.tags[0].code == 999, "Unknown tag not preserved");
        std::cout << "PASS: FWS/CWS/ZWS equivalence, every truncated prefix, oversized headers, "
                     "unknown tags\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
