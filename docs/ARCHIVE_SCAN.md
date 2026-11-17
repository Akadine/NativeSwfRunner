# External archive scan

The repository does not contain downloaded game binaries. Run the scanner against
your own local corpus:

```bash
python3 tools/scan_swf_corpus.py "SWF GAMES" \
  --runner build/native-swf-runner --jobs 16 --timeout 5 --exclude-avm2-titles \
  --format tsv --output debug-tmp/nsr-archive.tsv
```

`--exclude-avm2-titles` skips SWFs under these exact directory names:
`Bubble Tanks`, `Armor Games`, and `100 Latest-Swf-Games_dec-2011(387mb)`.
`SWF GAMES 2` remains included because it contains the current SWF3 AVM1 target
`17.swf`. Omit the switch for a full archive baseline or final scan.

The 2026-11-12 filtered five-second scan inspected 757 SWFs: 734 were
`Parsable: yes`, 22 were `Parsable: no`, and one timed out. The pre-Function2
report is `debug-tmp/nsr-swf-corpus-newobject.json`; it recorded 107
unsupported-action diagnostics across 54 movies, led by `0x8E DefineFunction2`
(54). After implementing the zero-preload/suppress-flags subset of DefineFunction2,
the scan found 46 diagnostics across 33 movies (757 inspected; 732 parsable,
22 not parsable, 3 timeouts); see `debug-tmp/nsr-swf-corpus-function2.json`.
After implementing `StopSounds`, the scan found 37 diagnostics across 24
movies. After correcting the `DefineFunction2` flag masks, the refreshed 1.5-second
scan found 26 diagnostics across 21 movies (757 inspected; 725 `Parsable: yes`,
22 `Parsable: no`, 10 timeouts). The most frequent stops were `0x24 CloneSprite`
(11), `0x26 Trace` (6), `0x27 StartDrag` (5), and `0x60 BitAnd` (2). After
implementing `Trace`, the latest 1.5-second scan found 20 diagnostics across 17
movies (757 inspected; 726 `Parsable: yes`, 22 `Parsable: no`, 9 timeouts).
Remaining stops are `0x24 CloneSprite` (11), `0x27 StartDrag` (5), `0x60 BitAnd`
(2), `0x25 RemoveSprite` (1), and `0x62 BitXor` (1). `Trace`,
`DefineFunction2`, `StopSounds`, and `SetTarget2` are no longer observed as
unsupported stops. The latest report is `debug-tmp/nsr-swf-corpus-trace.json`;
the prior report is `debug-tmp/nsr-swf-corpus-f2-flags.json`. `StringAdd` and
the supported user-defined `NewObject` path also remain absent from unsupported
stops. All observed codes have catalog entries; this is an execution coverage
list, not evidence of unknown operand widths. Timeout counts vary between runs.

The 5-second bound is the standard comparison profile. For the final capstone
scan, omit `--exclude-avm2-titles` and use `--timeout 15` (or `--timeout 20`);
allow a longer wall-clock window so unusually slow movies can finish parsing.

The scanner recursively finds `.swf` files, runs `--inspect` in an offscreen
process, applies a per-file timeout, and reports parsability, capability,
`inspect-error`, or `timeout` without copying or modifying source files.

The latest local snapshot contains 4,589 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 1,872 |
| Timeline-only | 1,240 |
| Inspect error | 283 |
| Timeout | 1,194 |

The 1.5-second bounded scan found one rejected AVM2 method for a malformed
variable integer; its byte offset is reported. Undefined and unsupported
opcodes remain explicit diagnostics. No explicit ClipAction decode failures
remain. Static DefineText, valid DefineEditText fields, bounded empty Button2
placeholders, and large-movie degraded nested-sprite recovery emit no partial
implementation warnings. Malformed DefineText payloads use bounded fallback
rendering with scoped diagnostics. Malformed morph edge streams now retain valid
bounds for fallback rendering. Unsupported morph fill styles now retain edge topology
with deterministic solid fallback palettes. Large SWFs with isolated root
timeline truncation retain decoded assets behind a bounded empty timeline;
compact malformed inputs remain strict failures. Large AVM2 movies also use
bounded fallback rendering for unresolved display/bitmap references and invalid
optional bitmap payloads.
Legacy PathsArePostScript (tag 25) is accepted as harmless producer metadata,
avoiding a false unsupported-capability diagnostic.
EnableTelemetry (tag 93) is likewise accepted as harmless producer metadata;
the affected archive movie still has separate unsupported capability diagnostics.
Nested sprite SetBackgroundColor changes are retained in the Timeline model,
so they no longer produce a false "not implemented" warning.
Bitmap-filled stroke styles now retain their bitmap ID and transform and use a
decoded bitmap brush during rendering when available.
PlaceObject3 surface and visibility flags are decoded and visibility is honored by
display rendering and hit testing;
reserved advanced bits continue to emit explicit diagnostics.
Button2 records with unknown producer filter kinds now retain their decoded state
geometry and stop at an opaque bounded filter tail.
Filter-list overflow, invalid convolution dimensions, and truncated known filter
payloads use the same state-preserving bounded fallback.
Oversized gradient filter color tables use that fallback as well.
Large SWFs with malformed nested frame-label strings recover the containing
sprite through bounded degraded playback; compact malformed label fixtures remain
strict failures. This snapshot retained 76 unterminated-string diagnostics and
732 bounded root-recovery diagnostics for follow-up.
The same recovery policy now applies at a shared 256 KiB body threshold; a
spot check of `color-link-a-pix-volume-1.swf` (421 KiB) reaches interactive
degraded playback after its malformed optional text data is reported.
Current capability signals are 0 partial-button files and 0 bounded
missing-embedded-glyph files. Malformed headers, truncation,
length mismatches, corrupted bitmap payloads, and timeout-sensitive startup
probes remain common in the external archive.

Counts vary with timeout and worker scheduling. These figures are a compatibility
baseline, not a claim that the archive is legally redistributable or that
`playable` means fully interactive. Re-run the scan after runtime changes.

The 2026-11-12 focused AVM1 scan used `--exclude-avm2-titles`, a 1.5-second
per-file bound, and 16 workers: 757 inspected, 725 parsable, 22 not parsable,
and 10 timeouts. It reported 26 unsupported-action diagnostics across 21
movies, led by CloneSprite (11), Trace (6), StartDrag (5), and BitAnd (2).
DefineFunction2, StopSounds, and SetTarget2 were absent as unsupported stops.
The report is kept locally at
`debug-tmp/nsr-swf-corpus-f2-flags.json`; it is not a checked-in archive.

A current 120-file symlinked sample produced 37 playable, 14 timeline-only,
27 inspect-error, and 42 timeout results. The sample no longer reported the
previous tag 25/93, bitmap-stroke, nested-sprite-background, or reserved
PlaceObject3 diagnostics. Producer-specific button filter kinds remain the
dominant button warning in that earlier sample; the full rescan below confirms
the recovery removed those diagnostics.

The complete refreshed scan used a 20-minute wall-clock limit and a 5-second
per-SWF bound and completed with the counts in the table above. The prior tag,
bitmap-stroke, nested-background, PlaceObject3, and Button2 filter diagnostics
remain absent.

The 14 files that returned a native-runner segmentation fault were also passed
through the independent FlashLite parser and all parsed successfully, including
their complete tag streams. FlashLite currently provides SWF/container and asset
decoding only; it has no ActionScript execution loop. This confirms the fault
cluster is in native-runner startup/runtime execution rather than container
parsing. FlashLite's inability to run these games reflects the library's
unfinished execution scope, not a claim that any of the SWFs are invalid or
broken.
