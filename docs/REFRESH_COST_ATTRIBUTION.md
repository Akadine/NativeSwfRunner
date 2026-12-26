# rabbitkiller refresh cost attribution

Measured with the probe's own profile switches (`docs/NSR_ENV_VAR.md` covers the switches). This note explains why
rabbitkiller's end-game animations do not animate yet, and what the next perf rung has to change.

## The refresh is the frame budget, the AVM1 actions are not

```
$ probe_runner.py --file debug-tmp/profq.txt --runner nsr   # NSR_PROFILE_FRAMES=1 NSR_PROFILE_AVM1_OPCODE_COSTS=1
  [session.profile] advance frames=1 elapsed=28440us actions=0 timeline_refresh=27970us/2 full=27970us subtree=0us
  [session.profile] AVM1 opcode costs 0x81:313us/1,0x06:6us/1
```

Two full refreshes per executed frame (`src/avm_session_playhead.cpp:697` bind-only, `:732` after the clip actions),
never subtree-limited (`subtree=0us`), while AVM1 action work is a few hundred microseconds.

## Where the time sits

```
$ probe_runner.py --file debug-tmp/speedq.txt --runner nsr                                          # 90 ticks
  rabbitkiller.swf  → real 10.946 s            (debug-tmp/duel-rk-sp2.txt, debug-tmp/duel-rk-sp3.txt)
  maske.swf alone   → real  8.031 s            (debug-tmp/duel-rk-sp-maske.txt)
  host-walk-order-level-stop-demo.swf → real 0.262 s
```

The loaded level (`maske.swf`, 2000 shapes, 625 sprites) is most of the per-frame cost; the host tree is small
(713 override inserts over 46 refreshes ≈ 16 nodes/refresh, `debug-tmp/duel-audit/rabbitkiller/nsr-prof3.worker.log`).

## Candidates measured and rejected

| Candidate | Measurement | Verdict |
| --- | --- | --- |
| Skip override writes in the bind-only pass (`computeRenderOverrides=false`) | `timeline_refresh` stayed `29875us/2` | no effect, reverted |
| Skip both bounds folds (`stampInstanceBounds`'s `walk(child, local, …)` and the identity-chain debug pair, scratch `NSR_SCRATCH_SKIP_*` gate) | 10.946 s → 10.069 s (8 %) | not the cost, scratch only |
| Bounded `getTimer` clock (`avm1ElapsedMilliseconds()` capped at 16 ms/call) | `first_div` 35 → 48 but `raw_nsr` 1056 → 1117 and shot `changed_pct` 9.8 → 96.8 | regression, reverted |

## Wall-clock behavior in timed scripts

RabbitKiller's `tag #00015 scope=sprite:108` compares elapsed `GetTime` against an authored 20 ms threshold before seeking its rabbit and level clips. Adobe defines `GetTime` as milliseconds since Player startup, and Ruffle reads a monotonic wall clock. NSR now does the same; it no longer advances a synthetic 60 Hz clock or forces time forward on every read. Therefore, two independently timed runs can take different branches when their execution costs differ (the earlier 90-tick runs measured 1.076 s in Ruffle and 10.946 s in NSR). The old threshold fixture and its branch assertion were removed because they pinned a timing outcome, not an opcode rule. Do not normalize `GetTime` to a title, frame count, or desired branch.

## Next rung

Make the level's binding cheap: pre-resolve per-frame placement lists and cache instance keys per (sprite, frame, parent key)
in `AvmSession::refreshBoundTimeline` (`src/avm_session.cpp:2393-`), or restrict the level refresh to changed subtrees using the
existing `onlySubtree`/`withinSubtree` parameters. Target: reduce the 90-tick `speedq.txt` runtime from 10.946 s toward
1.1 s, then re-run the RabbitKiller duel and compare its actual elapsed-time decisions and rendered state. Do not use a fixed
`first_div` or the old threshold fixture as a gate: `GetTime` now follows elapsed wall time, so timing-sensitive branches can
differ between independently scheduled runs.
