# `swf_builder.py`

Standard-library-only helpers for assembling SWF movie bodies and files. The
file wrapper supports SWF file versions 1 through 36, with `FWS` (uncompressed),
`CWS` (zlib), and `ZWS` (LZMA) signatures. CWS requires version 6 or later;
ZWS requires version 13 or later. The Adobe SWF specification revision number
is separate from the SWF file version stored in the file header. Versions 20
through 36 are accepted for files in the local corpus; documented tags retain
their individual minimum-version checks.

The module provides generic tag-record encoding, binary primitives, RECT,
MATRIX and color-transform encoders, structured timeline helpers, and a
`SWFBuilder` accumulator. `addTag(code, payload)` accepts numeric codes or
documented names from `TAG_CODES`. Known tag payload fields are checked when a
record is created and again when the complete SWF is built. Parsed fields are
checked with tag-specific readers; opaque media payloads are checked for their
required prefixes, lengths, and compression framing where the format exposes
them. Unknown extension tags are preserved as opaque payloads. The builder
enforces tag version gates, required `FileAttributes`, tag ordering, compression
metadata, and file lengths. `validateSWF` reports authored-file version and
frame-count mismatches as warnings while checking the payloads; `SWFBuilder`
enforces frame counts when it creates output. Errors are logged using the
Python port of `src/logger.cpp` in `tests/logger.py` and include a suggested
correction.

```python
from swf_builder import SWFBuilder, addPlaceObject2, addSetBackgroundColor

movie = SWFBuilder(width=13000, height=11000, frame_rate=30,
                   frame_count=1, version=19, compression="ZWS")
movie.frame(addSetBackgroundColor(20, 40, 80),
            addPlaceObject2(depth=1, character_id=7, x=2000, y=2000))
swf_bytes = movie.build()  # Adds End and returns a validated ZWS file.
```

## API

- Primitive encoders: `u8`, `u16`, `s16`, `u32`, `s32`, `u30`, `c_string`.
- Structures: `rect`, `matrix`, `color_transform`.
- Movie-body header: `addHeader(width, height, frame_rate, frame_count, xmin, ymin)`.
- Tags: `addTag`, `addPlaceObject`, `addPlaceObject2`, `addPlaceObject3`,
  `addPlaceObject4`,
  `addRemoveObject`, `addRemoveObject2`, `addSetBackgroundColor`,
  `addFrameLabel`, `addProtect`, `addNameCharacter`, `addScriptLimits`,
  `addSetTabIndex`, `addMetadata`, `addDefineBinaryData`, `addExportAssets`,
  `addImportAssets`, `addDefineVideoStream`, `addVideoFrame`, `addDoInitAction`,
  `addEnableTelemetry`, `addFileAttributes`, `addDoABC`, `addSymbolClass`,
  `addDefineSprite`, `addShowFrame`, and `addEnd`.
- File wrapper: `buildSWF(movie_body, version=19, compression="FWS")`.
- Stateful composition: `SWFBuilder(...).add(...).frame(...).build()`.
- Validation: `validateTagPayload(code, payload, version=19)` and
  `validateSWF(swf_bytes)`.

All coordinates passed to `rect` and translation arguments to `matrix` or
placement helpers are in twips. MATRIX scale and skew values are signed 16.16
fixed-point values. Color-transform terms are signed 8.8 values. `SWFBuilder`
automatically writes a default `FileAttributes` tag for SWF 8 and later; pass
`file_attributes=<flags>` to select a bitfield, or `file_attributes=False` and
add a custom `addFileAttributes(...)` record as the first root tag.

For a tag whose payload is not covered by a typed helper, encode its fields
with the primitives and structures, then pass those bytes to `addTag`. The
generic encoder can carry all standard tags and extensions; the validator
reports when it cannot fully inspect an opaque extension payload.
