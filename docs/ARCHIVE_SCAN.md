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
| Playable | 20 |
| Timeline-only | 349 |
| Inspect error | 548 |
| Timeout | 39 |

The inspection output included 233 rejected methods in this bounded run. The
0xf1 and 0x64 startup-opcode failures from the initial scan are no longer
present, the namespace/local/float group is covered as well, and the debug
opcodes 0x00/0x01 no longer appear, and the domain-memory/display-tree group
0x22/0x35/0x3b/0x5b is covered. The scalar domain-memory and decimal fallbacks
also removed 0x38, 0x39, 0x3d, and 0x33; only reserved 0x99 appeared in this
run. Counts can
vary slightly with the per-file timeout because some movies probe large or
malformed startup code. These figures are a compatibility baseline, not a claim
that the archive is legally redistributable or that `playable` means a game is
fully interactive. Re-run the scan after runtime changes.
