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

The current local archive snapshot contains 1,392 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 107 |
| Timeline-only | 453 |
| Inspect error | 675 |
| Timeout | 157 |

The inspection output included 123 rejected methods across twelve files. The
largest actionable blockers are morph fallback diagnostics (512 files),
static-text fallback (489), partial button behavior (483), editable-text
fallback/input (435), PlaceObject3 advanced flags (208), clip-action decode
failures (149), and timeout-prone startup/probing (157). The most frequent
rejected opcode bytes are 0x4c, 0x9a, 0x13, 0x96, 0xbe, and 0xe2; undefined
opcode bytes remain explicit diagnostics. Malformed inputs remain common: truncated binary
data, invalid headers, length mismatches, and corrupted bitmap payloads. Counts vary slightly
with the per-file timeout because some movies probe large or malformed startup
code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
