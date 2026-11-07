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

The current local archive snapshot contains 956 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 21 |
| Timeline-only | 350 |
| Inspect error | 548 |
| Timeout | 37 |

The inspection output included 243 rejected methods across the files that
reported method coverage. These figures are a compatibility baseline, not a
claim that the archive is legally redistributable or that `playable` means a
game is fully interactive. Re-run the scan after runtime changes.
