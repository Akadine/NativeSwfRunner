# External archive scan

The repository does not contain downloaded game binaries. Run the scanner against
your own local corpus:

```bash
python3 tools/scan_swf_corpus.py "SWF GAMES" \
  --runner build/native-swf-runner --jobs 8 --timeout 1 \
  --format tsv --output /tmp/nsr-archive.tsv
```

The scanner recursively finds `.swf` files, runs `--inspect` in an offscreen
process, applies a per-file timeout, and reports `playable`, `timeline-only`,
`inspect-error`, or `timeout` without copying or modifying the source files.

The current local archive snapshot contains 1,284 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 54 |
| Timeline-only | 420 |
| Inspect error | 628 |
| Timeout | 182 |

The inspection output included 33 rejected methods across four files. The
largest current blockers are PlaceObject3 advanced flags (140 files),
timeout-prone startup/probing (182 files), DefineText decode failures (420
files), and unsupported AVM2 opcodes 0xf5, 0xeb, 0xa7, 0x12, 0x9a, 0xbe, 0x92,
and 0xdb. Malformed inputs remain common: truncated binary data, invalid
headers, length mismatches, and corrupted bitmap payloads. Counts vary slightly
with the per-file timeout because some movies probe large or malformed startup
code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
