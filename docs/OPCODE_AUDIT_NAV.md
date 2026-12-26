# AVM1 opcode audit - navigation family (three sources)

Audited on the current tree (AVM1 action dispatch split across
`src/session_avm1_actions*.cpp`) against Adobe canon (`docs/swf-spec-19.txt`,
`docs/avm2overview.txt`) and the instrumented reference (`../RuffleTrace`). Every claim carries file:line.
Measured experiments that were reverted are summarized in
[`RULED_OUT.md`](RULED_OUT.md).

## Numbering corrections (Adobe canon)

Verified in `docs/swf-spec-19.txt:1742-1845`: `0x06` ActionPlay, `0x07` ActionStop, `0x08` ActionToggleQuality
(NOT NewStage), `0x1D` SetVariable (NOT SetFrame), `0x35` MBStringExtract, `0x3A` Delete, `0x3D` CallFunction
(NOT GotoAndPlay), `0x81` ActionGotoFrame, `0x8A` ActionWaitForFrame, `0x8B` ActionSetTarget, `0x96` ActionPush,
`0x9A` GetURL2, `0x9F` ActionGotoFrame2 (the goto-and-play/goto-and-stop action). The duel traces had been read
with the WRONG meaning: the rabbitkiller `offset=32 opcode=0x1d target=_level2.hase_3` lines are SET-VARIABLE
writes INSIDE the level's child clips, which is direct evidence that the level's CHILDREN run no frame block in
NSR at all (`avm1.clip._level2.cloner`, `_level2.hase_3` and `_level3.timer` answer in the reference against
missing or 1-valued keys in NSR, debug-tmp/duel-rk-child.txt and debug-tmp/duel-rk-ws.txt).

## Verdicts

| Tag | Verdict | Evidence |
| --- | --- | --- |
| `0x8A` WaitForFrame | DEVIATED -> **FIXED** in `bf0fd4d` (skip count now applied; pin `avm1.clip._root.playing` moved 0 -> 1 on `tests/fixtures/wait-frame-operand-shape.swf`, debug-tmp/duel-waitoperand-fixed.txt) | Adobe fixes UI16 `Frame` + UI8 `SkipCount`, Length 3 (`docs/swf-spec-19.txt:1832-1838`). NSR lowers it spec-shaped (`src/movie_avm1_lower.cpp:213-232`) but the runtime path never applies the skip: `executeAvm1WaitForFrameRuntimeGroup` (`src/session_avm1_actions_helpers.cpp:2095-2115`) logs "satisfied offline WaitForFrame action for frame N" and always continues. The reference tests `frames_loaded >= min(exprIndex, header_frames)` with a 1-based `exprIndex` and SKIPS `SkipCount` following records when that fails (`../RuffleTrace core/src/avm1/activation.rs:2376-2399`). |
| `0x8A` WaitForFrame (unlowered fallback) | FIXED | The fallback now requires the Adobe UI16 Frame + UI8 SkipCount layout and calls the same readiness check as the regular VM path (`src/session_avm1_actions_runtime.cpp`). The regular path's remaining gap is progressive loading: it treats all parsed frames as loaded, while Ruffle checks the target clip's live `frames_loaded` count. |
| `0x81` GotoFrame | DEVIATES (placement rebuild unproven) | Adobe: go to the specified frame (`docs/swf-spec-19.txt:1790`). Reference: `action_goto_frame` (`../RuffleTrace core/src/avm1/activation.rs:1480`) then `run_goto` (`core/src/display_object/movie_clip.rs:1717`) replays frame deltas and rebuilds placements. NSR routes root and selected-child navigation through different session paths; exact placement rebuild parity still needs a multi-frame fixture. |
| `0x9F` GotoFrame2 | PARTIAL | The normal lowered path supports the selected target clip and Play flag (`src/session_avm1_actions_navigation.cpp`). The unlowered fallback applies target navigation only for root/current targets and drops other target paths (`src/session_avm1_actions_helpers.cpp`); the fallback is not evidence of the normal path's semantics. |
| `0x06` Play / `0x07` Stop | FAITHFUL so far | Handlers at `src/session_avm1_actions_helpers.cpp:2661`, `2712`, `2734`; the Stop bookkeeping for loaded levels is state NSR must represent; no reference mismatch measured yet. |
| `0x8B` SetTarget | FAITHFUL SO FAR | Lowers to a name operand and re-targets following records (`src/movie_avm1_lower.cpp`). Empty target handling is pinned by the fixture correction in `tests/make_fixtures.py`. |

## Measured RULED OUT (neutral) attempts (all REVERTED to the committed tree)

1. Same-frame replacement in `timelineDepthRemovedOnFrame` (`src/avm_session_timeline.cpp:98`): a frame that removes a
   depth and re-places it was treated as present. Sweep stayed `40 fixtures x 2 engines, 13 failures` with the red
   set equal to debug-tmp/reds-baseline2.txt, and the duel kept `l2c` 0 with `NSR_0x8a_l3` 2 (debug-tmp/sweep-samerep.txt,
   debug-tmp/reds-samerep.txt, debug-tmp/duel-rk-same.txt).
2. Re-running the level's current frame script after `advanceFrames(credit)` when the host navigated it
   (`src/avm_session_playhead.cpp:973`): `raw_nsr` stayed 3301 and `NSR_0x8a_l3` stayed 2 (debug-tmp/build-navreentry.txt,
   debug-tmp/duel-rk-navre.txt).
3. WaitForFrame skip through a pending-skip counter consumed by the dispatcher (`src/avm_session.h`,
   `src/session_avm1_actions.cpp:485`, `src/session_avm1_actions_helpers.cpp:2095`): on the new
   `tests/fixtures/wait-frame-operand-shape.swf` the reference answers `avm1.clip._root.currentFrame` 1 with
   `frameEntries` 6 while NSR still answers 2 / 7 (debug-tmp/duel-waitoperand2.txt). The skip predicate NSR computes is
   SATISFIED because NSR reports every frame loaded (`loadedFrames = movie->timeline.frames.size()`), while the
   reference worker had only 1 frame loaded at that tick. The operand decode is NOT the divergence; the FRAMES-
   LOADED model is.

## Next rung (from this audit)

Give a clip an honest `framesLoaded`: the reference compares a progressively loaded count
(`../RuffleTrace core/src/avm1/activation.rs:2381-2399`) while NSR answers `movie->timeline.frames.size()` up front.
Then the `0x8A` skip rule becomes measurable on `tests/fixtures/wait-frame-operand-shape.swf` (`avm1.clip._root.currentFrame`
2 -> 1 and `frameEntries` 7 -> 6 at the first dump) and rabbitkiller gains `avm1.clip._level2.cloner.currentFrame`
and `avm1.clip._level2.hase_3.currentFrame`. Gates: 0 ` error:`, `runtime-tests` at or above 2183 assertions, sweep
reds equal to debug-tmp/reds-baseline2.txt, duel `l2c` 0 -> 15.
