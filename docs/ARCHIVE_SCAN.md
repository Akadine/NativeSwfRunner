# External archive scan

The repository does not contain downloaded game binaries. Run the scanner against
your own local corpus:

```bash
python3 tools/scan_swf_corpus.py "SWF GAMES" \
  --runner build/native-swf-runner --jobs 16 --timeout 5 \
  --format tsv --output /tmp/nsr-archive.tsv
```

The scanner recursively finds `.swf` files, runs `--inspect` in an offscreen
process, applies a per-file timeout, and reports `playable`, `timeline-only`,
`inspect-error`, or `timeout` without copying or modifying the source files.

The current local archive snapshot contains 4,589 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 240 |
| Timeline-only | 899 |
| Inspect error | 2,514 |
| Timeout | 936 |

The latest 1.5-second scan included one rejected method in one file for a malformed
variable integer (the decoder now reports its offending byte offset). Exception-bearing methods and comparison-branch opcode 0x13 methods
now route through the bounded interpreter and no longer appear as rejects. It also found no explicit
ClipAction decode failures; 895 files still report the broader partial-button
capability diagnostic and 195 report partially implemented ActionScript 1/2 button scripts.
The latest diagnostic inventory identified morph/static-text fallback, partial
button behavior (895), ActionScript 1/2 button scripts (195), and 27 actionable
startup-probe diagnostics as the largest current areas; malformed variable-integer input
is the only remaining rejected-method diagnostic. The scanner retains
per-file rejected-method and opcode diagnostics; malformed inputs remain common:
truncated binary data, invalid headers, length mismatches, and corrupted bitmap
payloads. Counts vary with the per-file timeout because some movies probe large
or malformed startup code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
