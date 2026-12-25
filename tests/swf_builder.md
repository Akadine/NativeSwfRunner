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
- Tags: `addTag`, `addButton`, `addPlaceObject`, `addPlaceObject2`, `addPlaceObject3`,
  `addPlaceObject4`,
  `addRemoveObject`, `addRemoveObject2`, `addSetBackgroundColor`,
  `addFrameLabel`, `addProtect`, `addNameCharacter`, `addScriptLimits`,
  `addSetTabIndex`, `addMetadata`, `addDefineBinaryData`, `addExportAssets`,
  `addImportAssets`, `addDefineVideoStream`, `addVideoFrame`, `addDoInitAction`,
  `addEnableTelemetry`, `addFileAttributes`, `addDoABC`, `addSymbolClass`,
  `addDefineSprite`, `addShowFrame`, and `addEnd`.
- AVM1 instrumentation: `addActionTrace(message)` returns a balanced
  `ActionPush(string)` + `ActionTrace` action sequence for insertion into an
  action block. `SWFBuilder.addActionTrace(message)` appends that sequence as a
  root-timeline `DoAction` tag.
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

`addPlaceObject(depth, character_id, type=1, ...)` selects the legacy tag 4,
PlaceObject2 tag 26 (`type=2`), or PlaceObject3 tag 70 (`type=3`). The dedicated
`addPlaceObject2` and `addPlaceObject3` functions remain available. Type 1
keeps its `transform` and `color` arguments; types 2 and 3 accept the optional
fields supported by their corresponding dedicated encoders.

`addButton(button_id, record_parts, type=1, actions=b"", swf_version=19)` wraps
complete button-record byte parts with the required end marker. Type 1 emits a
DefineButton tag with legacy BUTTONRECORDs; type 2 emits DefineButton2 with
BUTTONRECORD2s and computes ActionOffset from the encoded record lengths when
an action tail is present. BUTTONRECORD2 parts must include their
CXFORMWITHALPHA and any optional filter or blend fields. The action tail is
already encoded: ACTIONRECORDs for type 1 or BUTTONCONDACTIONs for type 2.

For a tag whose payload is not covered by a typed helper, encode its fields
with the primitives and structures, then pass those bytes to `addTag`. The
generic encoder can carry all standard tags and extensions; the validator
reports when it cannot fully inspect an opaque extension payload.

## AVM1 action-record validation

`validateTagPayload(12, …)` (`DoAction`) and `validateTagPayload(59, …)` (`DoInitAction`) walk
the ACTIONBLOCK's records and check two operand families that a hand-authored AVM1 fixture can
silently get wrong:

- `ActionPush` (`0x96`) operand pairs, against the documented type set in
  `docs/swf-spec-19.txt:1923-1937` (0 string, 1 float, 2 null, 3 undefined, 4 register, 5 boolean,
  6 double, 7 integer, 8 constant8, 9 constant16). The common authoring slip is a Python octal
  escape such as `b'\020\0'` (`0o20` = `0x10`), whose stray type marker NSR then rejects as
  `action 150 violates its resolved operand shape` (`src/session_avm1_actions.cpp:1297`).
- `ActionIf` (`0x9d`) and `ActionJump` (`0x99`) deltas, requiring the computed target
  (`record offset + 3 + operand size + delta`) to land on a record header, the same arithmetic
  NSR applies in `src/session_avm1_actions.cpp` `branch()`; a mid-record target is what makes
  NSR stop a frame script (`branch target is not an action boundary`) while the reference keeps
  executing the byte there, so an authored fixture must land honestly.

Both checks run only when the caller names the movie under validation via
`setValidationTarget(name)`, so the deliberate branch negatives can be skipped by name through
the module-level `VALIDATOR_EXCLUDE` set (`tests/make_fixtures.py` assigns the list, `tests/
swf_builder.py` declares the empty default); every other payload check still runs on those files.

## Planned follow-up: readable authoring mode

Keep the existing raw-payload mode with explicit `u16(n)` fields and add a
separate human-readable authoring mode so both styles remain available. For
constructions such as `u16(x) + addSomething(args, type) + u16(y)`, provide
`addPrefix()` and `addSuffix()` helpers that compute the required payload
lengths and return the corresponding `u16(x)` / `u16(y)` bytes. Add examples
for the readable mode here when that mode is implemented.
