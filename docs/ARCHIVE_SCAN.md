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

The current local archive snapshot contains 1,900 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 119 |
| Timeline-only | 487 |
| Inspect error | 1,103 |
| Timeout | 191 |

The latest three-second scan included 88 rejected methods across seventeen files.
The largest actionable diagnostics were morph fallback (535 files), partial
button behavior (540), editable-text fallback/input (447), and PlaceObject3
advanced flags (4); 191 files reached the scan timeout. The most frequent
rejected opcode bytes in this scan were 0x40, 0xc2, 0x13, 0xd9, 0xe6, and 0xeb;
undefined opcode bytes remain explicit diagnostics. Malformed inputs remain common:
truncated binary data, invalid headers, length mismatches, and corrupted bitmap
payloads. Counts vary with the per-file timeout because some movies probe large
or malformed startup code. These figures are a compatibility baseline, not a claim that the archive
is legally redistributable or that `playable` means a game is fully interactive.
Re-run the scan after runtime changes.
