# FlashLite source provenance

Upstream: https://github.com/lightspark/lightspark
Pinned revision: `c24accae28d677406bc5047ad7e0778a39bfd27b`
Retrieved: 2026-11-03

The full checkout in `~/.cache/native-swf-runner/upstream/lightspark` is a development reference. It is not a build dependency and is not linked into the runner.

## Extracted and adapted components

- `lib/flashlite/src/streams.h` and `streams.cpp`: derived from upstream `src/parsing/streams.h` and `streams.cpp`, retaining the zlib and SWF LZMA input filters. Removed `SystemState`, ActionScript exceptions, runtime types, logging, and the bytecode interpreter's memory stream. Fixed zero-byte EOF handling, invalid stream seek handling, decoder memory limits, and cleanup when truncated headers throw during construction. Header copyright and LGPL notices retained.
- `lib/flashlite/src/bitmap.cpp`: adapted from the format handling and palette/stride layout in upstream `src/parsing/tags.cpp`, `DefineBitsLosslessTag`. Replaced Flash runtime bitmap objects with an owning RGBA buffer, added input/palette/allocation checks, corrected the RGB15 row calculation, and handled premultiplied ARGB. Header copyright and LGPL notices retained.
- `lib/flashlite/src/swf.cpp` and the public API: new container parsing/interface code, licensed LGPL-3.0-or-later alongside the extracted library.

The extraction is deliberately incremental. There is no claim that FlashLite currently replaces the complete Lightspark runtime. The initial ABC parser, LLVM compiler, renderer, session implementation, and Qt shell are new code, not the Lightspark interpreter or player.

## Notices and dependencies

The modified library is LGPL-3.0-or-later. Full license texts are included in `licenses/LGPL-3.0.txt` and `licenses/GPL-3.0.txt`. Preserve upstream copyright notices and provide the modified library source when distributing it under these terms. The library is built as a shared object and its source/build instructions are supplied here.

The runner uses Qt, LLVM, zlib, and liblzma; those dependencies retain their own licenses. No Adobe Flash Player binaries, third-party game assets, or compiled game code are bundled. Test SWFs are generated from original test data in `tests/make_fixtures.py`.
