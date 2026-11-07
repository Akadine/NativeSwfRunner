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

The current local archive snapshot contains 1,469 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 119 |
| Timeline-only | 464 |
| Inspect error | 748 |
| Timeout | 139 |

The inspection output included 203 rejected methods across fifteen files. The
largest actionable blockers are morph fallback diagnostics (531 files),
partial button behavior (532), static-text fallback (504), editable-text
fallback/input (449), clip-action decode failures (153), PlaceObject3 advanced
flags (4), and timeout-prone startup/probing (139). The most frequent
rejected opcode bytes are 0x4c, 0x9a, 0x13, 0x96, 0xbe, and 0xe2; undefined
opcode bytes remain explicit diagnostics. Malformed inputs remain common: truncated binary
data, invalid headers, length mismatches, and corrupted bitmap payloads. Counts vary slightly
with the per-file timeout because some movies probe large or malformed startup
code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
