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

The current local archive snapshot contains 1,007 SWFs:

| Result | Count |
| --- | ---: |
| Playable | 34 |
| Timeline-only | 351 |
| Inspect error | 556 |
| Timeout | 66 |

The inspection output included 235 rejected methods in this bounded run. The
largest remaining blockers are malformed/non-SWF inputs (truncated data,
invalid headers, and length mismatches), corrupted bitmap payloads, AVM2 startup
operand-stack/super-property failures, malformed ClipAction records, and legacy
PlaceObject3 flag handling. Counts vary slightly with the per-file timeout
because some movies probe large or malformed startup code. These figures are a
compatibility baseline, not a claim that the archive is legally redistributable
or that `playable` means a game is fully interactive. Re-run the scan after
runtime changes.
