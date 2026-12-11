# rabbitkiller refresh cost attribution

Measured with the probe's own profile switches (`docs/NSR_ENV_VAR.md` covers the switches). This note explains why
rabbitkiller's end-game animations do not animate yet, and what the next perf rung has to change.

## The refresh is the frame budget, the AVM1 actions are not

```
$ probe_runner.py --file debug-tmp/profq.txt --runner nsr   # NSR_PROFILE_FRAMES=1 NSR_PROFILE_AVM1_OPCODE_COSTS=1
  [session.profile] advance frames=1 elapsed=28440us actions=0 timeline_refresh=27970us/2 full=27970us subtree=0us
  [session.profile] AVM1 opcode costs 0x81:313us/1,0x06:6us/1
```

Two full refreshes per executed frame (`src/session_playhead.cpp:697` bind-only, `:732` after the clip actions),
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

## Why it blocks the animations

rabbitkiller's `tag #00015 scope=sprite:108` DoAction stores `GetTime` into `oldtime` and next visit compares the delta
against 20 ms (`push threshold`, `GetVariable`, `Subtract`, `Less`, `If 0x9d` → `SetTarget` + `GotoFrame` + `Play`).
Ruffle measures its own wall clock (`../RuffleTrace/core/src/avm1/activation.rs:1250-1263`) at ~12 ms per processed frame
(90 ticks in 1.076 s, `debug-tmp/duel-rk-sp1.txt`), so it jumps; NSR's own cost is ~89 ms per frame (10.9 s for the same
90 ticks, plus `read=oldtime value=1032`/`write=oldtime value=1121` in `debug-tmp/duel-audit/rabbitkiller/nsr-var*.worker.log`)
so the branch falls through and the rabbit, sling-hand and crosshair clips never seek. `avm1-get-time-frame-limiter-demo.swf
` (tests/make_fixtures.py, pins from tests/emit_assertions.py) pins that shape: the reference answers `_root.frameEntries` 5
with `_root.currentFrame` 1, NSR answers 2 and 2.

## Next rung

Make the level's binding cheap: pre-resolve per-frame placement lists and cache instance keys per (sprite, frame, parent key)
in `Session::refreshBoundTimeline` (`src/session.cpp:2393-`), or restrict the level refresh to changed subtrees using the
existing `onlySubtree`/`withinSubtree` parameters. Target: `speedq.txt` 90 ticks from 10.946 s toward ~1.1 s, which brings the
`getTimer - oldtime` delta inside the 20 ms threshold; then re-measure the limiter pins, `clickplayq.txt` (expect `first_div` past
35, `raw_nsr` toward 112) and `g1shotq.txt` under the ≤15 % `changed_pct` gate.
