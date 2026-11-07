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

The current local archive snapshot contains 1,373 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 92 |
| Timeline-only | 444 |
| Inspect error | 666 |
| Timeout | 171 |

The inspection output included 35 rejected methods across eight files. The
largest actionable blockers are PlaceObject3 advanced flags (193 files),
partial button behavior (467), static-text fallback (472), editable-text
fallback/input (418), clip-action decode failures (146), morph fallback
diagnostics (494), and timeout-prone startup/probing (171). Sparse rejected
opcode cases include 0x9a, 0xe6, 0xeb, 0xb9, and 0x4f; undefined opcode bytes
remain explicit diagnostics. Malformed inputs remain common: truncated binary
data, invalid headers, length mismatches, and corrupted bitmap payloads. Counts vary slightly
with the per-file timeout because some movies probe large or malformed startup
code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
