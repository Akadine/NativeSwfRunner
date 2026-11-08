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

The current local archive snapshot contains 4,568 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 124 |
| Timeline-only | 672 |
| Inspect error | 2,047 |
| Timeout | 1,725 |

The latest 1.5-second scan included 4 rejected methods across two files that exposed
method diagnostics and 20 actionable startup-probe diagnostics. It also found no explicit
ClipAction decode failures; 651 files still report the broader partial-button
capability diagnostic.
The latest diagnostic inventory identified morph fallback (718 files), static
text glyph fallback (686), partial button behavior (651), and 20 actionable
startup-probe diagnostics as the largest current areas. The scanner retains
per-file rejected-method and opcode diagnostics; malformed inputs remain common:
truncated binary data, invalid headers, length mismatches, and corrupted bitmap
payloads. Counts vary with the per-file timeout because some movies probe large
or malformed startup code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
