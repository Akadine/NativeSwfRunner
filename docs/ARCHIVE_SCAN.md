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

The current local archive snapshot contains 3,537 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 245 |
| Timeline-only | 803 |
| Inspect error | 1,985 |
| Timeout | 504 |

The latest three-second scan included 244 rejected methods across 47 files that
exposed method diagnostics.
The earlier diagnostic inventory identified morph fallback, partial button
behavior, editable-text fallback/input, and PlaceObject3 advanced flags as the
largest actionable areas. The scanner retains per-file rejected-method and
opcode diagnostics; malformed inputs remain common:
truncated binary data, invalid headers, length mismatches, and corrupted bitmap
payloads. Counts vary with the per-file timeout because some movies probe large
or malformed startup code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
