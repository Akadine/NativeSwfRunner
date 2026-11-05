# Runtime demo SWFs

These generated movies are test inputs, not game assets. Run `python3
tests/make_fixtures.py` to regenerate them.

- `avm2-demo.swf`, `avm2-demo-fws.swf`, and `avm2-demo-zws.swf` exercise AVM2 startup, timelines, and all three SWF container encodings.
- `symbolclass-demo.swf` checks `SymbolClass` document metadata.
- `sound-demo.swf` checks embedded sound extraction.
- `sound-multi-demo.swf` checks multiple embedded sound IDs and formats.
- `bad-sound-demo.swf` checks rejection of truncated MP3 sound data.
- `display-list-demo.swf` checks placement and removal across timeline frames.
- `bitmap-suite-demo.swf` checks palette, RGB15, and ARGB lossless bitmap assets together.
- `transform-demo.swf` checks parsed scale and translation matrices.
- `placeobject3-demo.swf` checks basic PlaceObject3 character placement.
- `blend-mode-demo.swf` checks PlaceObject3 blend-mode preservation.
- `multi-depth-demo.swf` checks independent display depths and selective removal.
- `alpha-transform-demo.swf` checks PlaceObject2 alpha color transforms.
- `mask-demo.swf` checks safe handling of unsupported display-list masks.
- `bad-abc-demo.swf` checks graceful rejection of malformed AVM2 bytecode.
- `avm1-demo.swf` checks explicit handling of legacy DoAction bytecode.
- `empty-timeline-demo.swf` checks valid background-only movies.
- `bad-placement-demo.swf` checks rejection of truncated display-list records.
- `morph-demo.swf` checks explicit handling of unsupported morph shapes.
- `interactive-placeholder-demo.swf` checks Button action payload and EditText compatibility warnings.
- `clip-action-demo.swf` checks opaque PlaceObject2 ClipAction payload preservation.
- `text-placeholder-demo.swf` checks static text compatibility warnings.
- `bad-bitmap-demo.swf` checks rejection of corrupted lossless bitmap data.
- `bad-jpeg-demo.swf` checks rejection of malformed JPEG image data.
- `asset-placeholder-demo.swf` checks safe diagnostics for unsupported font, video, and filter tags.
- `truncated-fws.swf`, `truncated.swf`, and `truncated-zws.swf` check malformed FWS, CWS, and ZWS containers.
- `resource-limit-demo.swf` checks rejection of an oversized declared tag payload.
- `deep-nesting-demo.swf` checks the sprite nesting safety limit.
- `nested-depth-demo.swf` checks several valid nested sprite levels render correctly.
- `replace-depth-demo.swf` checks replacing a character at an existing depth.
- `nested-replace-demo.swf` checks animated child rendering after parent removal and replacement.
- `invalid-remove-demo.swf` checks safe handling of removing an empty display depth.
- `frame-count-mismatch-demo.swf` checks rejection of inconsistent timeline metadata.
- `background-change-demo.swf` checks timeline background changes across frames.
- `frame-label-demo.swf` checks root timeline frame-label parsing.
- `bad-frame-label-demo.swf` checks rejection of unterminated frame labels.
- `label-edge-demo.swf` checks duplicate and UTF-8 frame-label lookup.
- `sprite-label-demo.swf` checks labels and anchors inside nested sprite timelines.
- `bad-sprite-label-demo.swf` checks rejection of unterminated nested sprite labels.
- `bad-symbolclass-demo.swf` checks rejection of unterminated linkage metadata.
- The remaining fixtures cover nested sprites, malformed references, compressed files, lossless bitmaps, and unsupported tags.
- `interaction-display-demo.swf` combines nested transforms and masks for display/hit-test coverage.
- `edit-text-demo.swf` checks printable DefineEditText content extraction.
- `event-display-demo.swf` combines button metadata with a rendered display target.
- `clipped-bitmap-demo.swf` checks bitmap placement under a display-list clip depth.
