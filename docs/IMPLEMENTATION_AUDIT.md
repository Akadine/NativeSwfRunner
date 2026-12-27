# NativeSwfRunner implementation audit

See [`RULED_OUT.md`](RULED_OUT.md) for measured approaches that were reverted
or not retained.

## 2026-12-27: alphabase56 Goto-bound first-div ordering

The room-09 hover duel had equal action counts (4,554 raw / 4,400 normalized)
but `first_div=16`: NSR dispatched `neso`, then `instance603`, then the nested
player's `degrad`; Ruffle dispatched `degrad` before those siblings. Queue
logging showed that `degrad` was freshly bound during a timeline-authored Goto
with `__avm1ClipExecutionSequencePreassigned` set. Its earlier sequence was
older than the direct siblings even though the Goto bind attached it after
them. A fresh preassigned child now receives its live-list sequence at that
bind point only for a host timeline-Goto bind (`avm1GotoBindEntryQueue`); loaded
levels keep their existing queue behavior. Regular player-pass reassignment
was tested separately, measured neutral on the title route, and reverted;
broad queue promotion remains unchanged.

`avm1-goto-preassigned-nested-sibling-order-demo.swf` pins the Goto-bind case:
before the fix NSR produced `order=21` while Ruffle produced 12; after the fix
both produce 12. `runtime_tests.cpp` checks the same scalar. A separate
host-only regular player-pass tie-break uses authored placement-vs-DoAction
order (`avm1-nested-player-sibling-pass-order-demo.swf`, `order=132`); loaded
levels retain the previous comparator.
The real room-09 hover now matches all 4,400 normalized records
(`duel-door-hover-goto-resequence.probe.txt`, `first_div=None`).

Validation: Debug runtime-tests pass 2,808 assertions, CTest passes 4/4 (audio
excluded in the container), and the full fixture sweep passes 166 fixtures × 2
engines with zero failures. The Release `native-swf-runner` and `runtime-tests`
targets were rebuilt in `build/` with diagnostics/scalars and timing off; no
Release fixture suite was run. A scalar-dependent Release runtime check is not
used as a gate in that configuration.

## 2026-12-26: alphabase56 Button2 rollover at frame entry

The east-room trace's `first_div` was a DefineButton2 rollover action, not an
east-click handler: Ruffle ran the 15-record `IdleToOverUp` condition on
button asset 235 (`instance216`). In the deliberate 12-frame early-click
route, that action first appears at normalized row 4728 on Ruffle while NSR
has not hit the button yet. The hover-only probe after those same 12 frames
matches; the difference is at the click boundary. With one more frame before
the click, the button enters under the stationary pointer and both engines run
the condition at frame entry; the east-click and +4/+8-frame trace windows all
match (`duel-rollover-fixed-frame13.probe.txt`, `first_div=None`). This keeps
the remaining one-frame boundary visible rather than normalizing away the
button target or changing the global playback clock.

The generated `avm1-button2-late-hover-swf6-demo.swf` isolated the engine
behavior. Before the fix, hovering over its empty first root frame made NSR
run the future button's condition (`lateButtonHoverCount=1`) while Ruffle
stayed at 0. `Movie::buttonAtPoint` had applied the first-populated-root-frame
fallback to AVM1 even though the existing convention is AVM2-specific. The
fallback is now gated by `actionScript3`. Separately, frame binding refreshes
the button's visual hit target several times before scripts settle, so
`AvmSession` now keeps the last condition-action target separately and
dispatches the one matching hover/drag transition after the frame's pointer
target has settled. The fixture asserts count 0 before and after the early
pointer move, then count 1 on frame 2; it passes on both engines. No SWF or
generated assertion JSON is tracked; `tests/make_fixtures.py` and
`tests/emit_assertions.py` remain the sources.

Validation: Debug runtime-tests pass 2,802 assertions, Debug CTest passes 5/5,
and the full fixture sweep passes 164 fixtures × 2 engines with zero failures.
The Release `native-swf-runner` and `runtime-tests` targets rebuild in `build/`
with diagnostics/scalars disabled; the external fixture suite is not run
against that configuration.

## 2026-12-24: digininja target lookup and first-div

The headless route (play, hold Up for five frames, release Up, then press
Space) reaches the attack handler in both engines: `avm1.root.exp` changes
from 0 to 20 and `jump=1`/`adelay=1`; holding the key through nine more frames
without another key event leaves `exp=20` in both. The physical GUI had a
separate Space bug: Qt supplied the printable blank `" "`, and
`decodeHostKey()` trimmed it before it could map to Flash key code 32.
`keyInputToken()` now emits the named `SPACE` token. The Qt surface forwards
auto-repeat press/release events, matching Ruffle Desktop's handling of every
Pressed/Released event. Printable text remains a separate event for EditText.
A runtime test feeds synthetic physical Space events through
`QtDisplaySurface` into the generated SWF 4 `CondKeyPress(32)` fixture and
confirms repeat cycles reach the SWF handler.

The title's input code is also event-based: `--inspect` reports the SWF 4
controller button (asset 136) with `CondKeyPress` handlers for Left/Right/Down/
Up (button codes 1/2/15/14) and Space (32). The actions select the `lwalk`/
`rwalk` and `jumpl`/`jumpr`/`jumpu` labels. No `Key.isDown` query is present in
the SWF, and asset 136 has no key-up condition. Thus movement/jump duration is not being lost
from NSR's held-key table; the game responds to discrete key-press actions and
any continued movement is its own timeline behavior. Ruffle Desktop likewise
forwards each pressed/released window event without a repeat filter
(`../RuffleTrace/desktop/src/app.rs`), so NSR now does the same at the Qt
boundary. This classifies the observed hold behavior as authored game input
logic, not a missing `Key.isDown` engine state.

The opcode probe's `first_div=46` is an observer-name offset, not an opcode or
state divergence: NSR's unnamed root placements are `_root.instance208` and
`_root.instance207` where Ruffle calls the same adjacent placements
`_root.instance209` and `_root.instance208`. The traced offsets, opcode codes,
stack depths, and resulting hit counters agree. Removing only the `target=`
field leaves all 65,724 normalized rows identical. No trace normalization
change was made because erasing generated instance identities could hide a
real target change.

The longer idle and repeat probes found the actual behavior mismatch behind
the apparently name-only `first_div`. Before the fix, after stripping only
`target=` from the normalized rows, idle-15 first diverged at row 139349:
NSR's sprite-95 collision action entered the score branch while Ruffle moved
to the next clip action. Its
`GetProperty("/map/b", _x/_y)` reads had both collapsed to `-1638.4`: the game
had moved `b` to approximately `(-1851.95,-1714.5)`, but
`syncDisplayMatrixCache` saturated the 16.16-twip cache to a signed 32-bit
value. The collision script therefore saw zero distance and awarded another
10 points each time it revisited the check. The trace's raw `first_div=0`
remains an unnamed-instance target-path offset, not this branch mismatch.

Translation caches now preserve the entire signed 32-bit SWF twip range while
the matrix's linear terms remain signed 16.16. The generated
`avm1-wide-script-translation-swf4-demo.swf` sets `_x=-1852` and `_y=-1900`
then reads them with `GetProperty`; before the fix NSR returned `-1638.4` for
both while Ruffle returned the authored values, and both engines now pass.
After the fix, `up-space-idle-watch.probe` keeps `exp=20` from the first hit
through 120 idle frames, and the explicit second-KeyDown route also stays at
20 in both engines. The first-space, idle, and repeat traces have identical
offset/opcode/stack rows after removing only target paths; the target-aware
`first_div` is retained so path differences are not hidden.
The broad scalar report still shows root `frameEntries=4/6` and
`clipPlayingAtExecPass=1/0`; this separate state residue does not reintroduce
the score branch or a targetless opcode-stream difference.

The playback slowdown was in repeated AVM1 target resolution. A Debug profile
of the active map measured 793 `GetProperty` dispatches at 313,599 µs in one
frame. Most lookups resolve the same named children under the map; each target
component was rescanning the full child list and rechecking live names, handles,
placement state, and depth. `AvmObject::targetChildByName` now caches the
lowest-depth placed match per parent and name. Child-list operations and
changes to `name`, `depth`, `__timelineInstanceHandle`, or `__timelinePlaced`
invalidate that parent's lookup cache; it is bounded to 512 names per parent.
This preserves live renames and duplicate-name ordering while avoiding the
repeated scan. The same profiled opcode set now costs 26,021 µs, and the whole
profiled advance fell from 662,376 µs to 469,587 µs. A bounded recursive
character-bounds cache also reuses `_width`/`_height` bounds by character,
frame, and placement path and clears with button/asset invalidation.

Runtime coverage checks duplicate-depth selection, rename, depth and placement
changes, insertion/removal, and case-insensitive lookup. Existing generated
fixtures continue to pin dynamic `_width` changes and nested duplicate-target
writes. The new wide-translation fixture covers out-of-range script-set `_x`/
`_y` readback. Validation: runtime-tests pass 2,745 assertions, Debug CTest
passes 4/4, and the full fixture sweep passes 148 fixtures × 2 engines with
zero failures. Release `native-swf-runner` and `runtime-tests` targets rebuilt
in `build/` with diagnostics/scalars off; Release fixture tests are omitted.

## 2026-12-25: alphabase56 nested-goto first-div ordering

The `first-div-entry-order.probe` route into the reported `alphabase56.swf`
room first diverged at normalized row 3350: NSR ran `rotat.move` frame 1's
Stop before the pending `neso` frame-1 action, while Ruffle ran the nested
`rotat/move` entry before `neso`. The destination was sought by the existing
`x0y0` frame-10 action while its placement-born descendants were still queued.
The previous Release result was reproduced as `order=421365`; Ruffle's
result is `order=412356`. The first three digits distinguish pending
Rotat/Move/Neso entries; the final three verify that direct siblings in the
Move destination keep their authored PlaceObject tag order even when their
display depths are reversed.

`DeferredFrameScript` now records the action clip/frame responsible for a
nested navigation. `reorderAvm1GotoBindEntries` uses that owner frame to
order matching placement-born entries around the goto destination by their
hierarchical `__timelinePlacementTagOrder` path. This drains a placed child's
subtree before the parent's next placement while retaining direct siblings'
tag order; sorting by depth alone reverses the fixture's Move children and is
incorrect. The generated `avm1-first-div-entry-order-demo.swf` pins
`order=412356`; old Release gives `421365`, and the fixed Debug runner matches
Ruffle. Replaying the live route now produces 12,741 normalized rows on each
engine with `first_div=None`, resolving both the original row-3350 mismatch
and the deeper `degrad` versus `corps/tire` row-3367 mismatch.
The separate no-SPACE window (`space-after-demo-state.probe`) still reports
`first_div=18897`: NSR's `objets.x0y1.instance9` Stop precedes Ruffle's
`gentil.x0y1.rotat.move.perso.marche.degrad` frame action. Adobe SWF 19 §7.4
(`docs/swf-spec-19.txt:1757-1760`) says triggered actions are added to an
action list and drained until empty, but does not define a destination-sequence
sort. Ruffle's `Avm1::run_frame` traverses `clip_exec_list`
(`../RuffleTrace/core/src/avm1/runtime.rs:502-548`), `MovieClip::do_action`
appends frame actions, and `ActionQueue::queue_action`/`pop_action` use
`push_back`/`pop_front` (`../RuffleTrace/core/src/context.rs:524-568`); Goto
destination actions use that same FIFO queue. The destination clip's own
instantiation sequence therefore must not reorder an already queued action.

The focused NSR queue trace shows the Stop destination was queued from
`instance9` at sim 48 (source sequence 699, action sequence 1651); the next
regular `degrad` frame-2 entry has sequence 2358 at sim 49. The route still
diverges, so the unresolved part is the source-Goto/pass timing, not the nested
placement-order fix. A sequence/pass assignment was added to newly queued
`runParentFrameScript` entries, but this route does not enqueue that path during
an active player pass and the change does not move `first_div`. Keep the live
remainder open; do not change script frame counts or add a placement-path
filter. An attempted sequence/pass assignment for queued
`runParentFrameScript` entries was ruled out and reverted: the live route did
not enqueue that path during an active player pass, and its first-divergence
row stayed 18897. Likewise, suppressing Goto destinations during the pre-root
drain and leaving them for the post-root drain had no effect. Keep the next
investigation on the source Goto's actual pass slot and Ruffle's action-queue
entry, not on either neutral change. The later Ruffle `degrad` entry originates
in the normal global-list pass: `degrad` frame 1 queues frame 2 before the
later `x0y1` visits (exec orders 136 and 253), then the action waits for FIFO
dispatch. NSR's next aligned entry is a `source=regular` frame-2 entry at sim
49/sequence 2358; its earlier sim-48 entry is a separate loop iteration. The
`instance9` Goto destination Stop falls between them in NSR. Before SPACE,
both root playheads are at frame 36, but `frames_advanced_total` is 70/71; do
not paper over that observation with tick shifting. The next question is why
the normal `degrad` entry reaches Ruffle's queue one pass before NSR's matching
regular entry.
A generated Goto-bound-child control now
pins Ruffle's queue order at `order=243`; promoting that child to the regular
pass by its clip sequence regressed NSR to `order=234`, so that candidate was
reverted as well. The control remains green with the current behavior. Fixture
generation reported zero validation failures; runtime-tests passed 2,764
assertions; CTest passed 4/4 in the container and `audio-backend` passed 1/1 on
the host.

A separate detached-entry defect is fixed: when a child frame-1 entry queues a
self-Goto and a sibling Goto removes that child before the queue drains, NSR
previously ran the stale destination Stop. The generated
`avm1-removed-clip-goto-stop-order-demo.swf` was Ruffle `order=2` / NSR
`order=3` before the liveness check; both now return `order=2`, and the
runtime pin confirms the removed child no longer has a placed currentFrame.
On alphabase56's no-SPACE route, this moves the first divergence from 18,897
to 34,910 normalized actions. The remaining difference is the
`x0y1` destination Stop versus its `rotat/move` child entries; that global
pass-order issue remains open. A measured preassigned-sequence promotion moved
the divergence earlier to 32,928 and left its control red, so it was reverted;
see `docs/RULED_OUT.md`. At sim 52, the NSR bind trace gives the newly bound
`rotat` and `rotat.move` entries preassigned clip sequences 2964/2965 but
leaves their deferred `executionSequence` at 0. Ruffle's filtered execution
list has the matching `move/rotat` entries before `x4y2`; the unresolved
question is how those entries join the current action pass without also
promoting a nested Goto cohort. Evidence:
`debug-tmp/alphabase56/nsr-detached-liveness-final.worker.log`,
`ruffle-exec-list-order.worker.log`, and `duel-exec-list-order.probe.txt`.

## 2026-12-25: root Goto over a removed depth and sibling Goto Stop ordering

The imported Ruffle order fixtures `execution_order1-4`, `goto_execution_order`,
`goto_execution_order2`, and `goto_advance1` passed NSR. `goto_advance2` was red:
Ruffle traced its one-frame child twice, while NSR traced it once. Its root Goto
skips an authored RemoveObject2 and lands on a new placement at the same depth;
the binder had kept the old instance because its object still had
`__timelinePlaced=true`. `refreshBoundTimeline` now treats a changed placement
birth after a prior depth removal as a one-time fresh lifetime, unplaces the
reused subtree, and runs the new frame-1 entry. The generated
`avm1-root-goto-skips-remove-replacement-entry-demo.swf` pins both trace lines
and the destination frame. The imported `goto_advance2` now passes.

`avm1-goto-destination-stop-player-pass-order-demo.swf` separately places a
regular sibling action and a sibling Goto source/destination; both engines
preserve the expected `order=23` (regular action before destination Stop). This
is a positive control, not a reproduction of the live mismatch. The
alphabase56 route still diverges at `first_div=18897` after this change. The
targeted imported ordering/advance fixtures are 8/8 green; the Debug suite
reports 2,769 runtime assertions, CTest 5/5, and 157 fixture pairs with zero
failures. `make_fixtures.py` now runs `emit_assertions.py` after generation so
these regression pins are refreshed by the single documented generator command.

## 2026-12-23: retain FrameLabel aliases for AVM1 ActionCall

The seeded `bugz.swf` duel exposed a missed collision check: after Play Again,
Ruffle's opcode trace entered `_root.instance18`'s frame-2 `check` actions, but
NSR returned from `ActionCall` without running them. A focused trace enabled
before the input first diverged at normalized row 723. The SWF places both
`check` and `loop` FrameLabels on that same frame; `Timeline.labels` was a
single-value `QMap`, so parsing the second label replaced the first and the
call to `check` resolved as a no-op. This also changed later random-draw
ordering and left the hit's life counter unchanged.

`Timeline.labels` is now a `QMultiMap`, preserving all frame-label aliases for
the existing case-sensitive/case-insensitive lookup rules. Opt-in AVM1 tracing
reports unresolved `ActionCall` labels with the target timeline and available
labels. The existing SWF 4 `avm1-action-call-demo.swf` fixture now gives its
helper frame both `sub` and `sub-alias` labels and pins both lookups, while its
existing `call("sub")` action proves the original alias still executes.

On the seed-13 Bugz route, both engines now match the full normalized opcode
trace (`first_div=None`). Hitting the red enemy at `(400,364)` changes lives
from 4 to 3 and score from 0 to 1 in both engines; the bug and enemy positions
also match at the following dump. This confirms the initial seed was not the
cause: the overwritten label skipped a script branch and its random draws.

Validation: runtime-tests pass 2,732 assertions. The full Debug scalar fixture
sweep and Release build results are recorded in `TODO.txt`; Release fixture
tests are intentionally omitted because scalars are compiled out.

## 2026-12-23: reset transforms on fresh timeline placements

The reported `aa_s2.swf` fish and `aa_s3.swf` squirrel were offstage after a
retry. On the first Play route, both NSR and Ruffle reach the game's `YOU LOSE`
screen before the player clip is present, so that initial behavior is shared;
no Adobe32 comparison was made after the user asked to drop that check.

On the retry, Ruffle re-places root clip `p` at its authored spawn point, but
NSR reused the detached `AvmObject` with its previous `__timelineChanged_x/y`
and `__timelineObserved_x/y` markers. The old script transform therefore
overrode the new PlaceObject2 matrix. `AvmSession::refreshBoundTimeline` now clears
those per-display-property markers only when `__timelinePlaced` says the child
is entering a fresh placement lifetime; an already-placed rebind still keeps
its script-mutated matrix.

`avm1-fresh-placement-resets-transform-demo.swf` pins the failure: frame 1
moves `p` to `(320,-700)`, frame 2 removes it, and frame 3 re-places it at
`(160,240)`. Before the fix NSR kept `(320,-700)` while Ruffle reported
`(160,240)`; after the fix the shared fixture assertions pass on both engines.
The retry route also puts aa_s2's player at `(330.5,149.5)` and aa_s3's at
`(79.55,384.45)` in both NSR and Ruffle.

Validation: runtime-tests passed 2,728 assertions, Debug CTest passed 4/4,
and the full scalar fixture suite passed 147 fixtures × 2 engines with zero
failures. The Release runner and runtime-tests targets were rebuilt with
`NSR_ENABLE_DIAGNOSTICS=OFF`; the scalar fixture suite is Debug-only.

## 2026-12-23: baseball mouse target and batter

The report for `baseball.swf` (game 41413) could not be reproduced as an NSR
runtime mismatch. The game needs its rank/PLAY route before the pointer-driven
interaction is visible. After starting that route, moving the pointer changes
both `_root.game.atari` (the target) and `_root.game.tango` (the batter) in NSR
and Ruffle. On the pinned route, moving to stage `(60,186)` puts them at x=164
and x=128; moving to `(300,150)` puts them at x=196 and x=144. The movement is
constrained by the game's own logic rather than placing either object directly
under the pointer. Both engines report the same values and render the same
interaction; the user confirmed it is working. No runtime change was needed.

Validation: the focused dual-engine probe is
`debug-tmp/baseball/duel-baseball-play-follow.probe.txt`; runtime-tests, CTest, the full
dual-engine fixture suite, and the Release rebuild are recorded in `TODO.txt`.

## 2026-12-23: beermat multiline instruction wrapping

The `beermat.swf` intro's `EditText` enables both Multiline and WordWrap, and
its paragraph separators are carriage returns. NSR previously split only on
line feeds and ignored WordWrap, so it painted the whole paragraph as one
horizontally fitted run. The parser now retains the WordWrap bit, and both
editable-text render paths normalize CRLF/CR, preserve authored paragraph
breaks, and wrap at the field's available width. The fallback-font path uses
the authored font height for line spacing. Long words still break by glyph so
they remain visible in narrow fields.

`edit-text-word-wrap-demo.swf` pins a CR-separated multiline field with
WordWrap and verifies text appears below its first line. The frame-60 duel
shows the beermat instructions as separate readable rows instead of overlapping
(`debug-tmp/beermat/nsr-beermat-fixed-intro.frame` and
`debug-tmp/beermat/ruffle-beermat-fixed-intro.frame.png`).

Validation: runtime-tests pass 2,731 assertions; CTest passes 4/4; the full
fixture sweep passes 147 fixtures × 2 engines with zero failures. The Release
`native-swf-runner` was rebuilt in `build/` with diagnostics/scalars off; no
Release fixture tests were run.

## 2026-12-23: bowling pin-render slowdown

Replayed `bowling-(0001).swf` with an off-yellow 25-frame GO hold, then a
second roll and the next-turn reset. The slowdown was in rendering, not pin
physics: each active pin's shape 280 carries a bitmap fill, and the renderer
was converting and color-transforming all 1024×768 texels again for every pin
draw. Profiling measured about 120 ms per pin in Debug. `Movie::drawCharacter`
now caches transformed bitmap texels by bitmap ID and the complete color
transform, with a 16-entry/32 MiB bound. The cold conversion uses direct
ARGB32 scanlines while preserving the existing per-channel rounding and clamp.

The Release worker was measured at its default 2.25× scale using raw RGBA
frames (5,132,160 bytes each). Ready renders warm to a 52.3 ms median; after
the first partial hit, the median is 54.2 ms, the second-roll median is 52.6
ms, and the next-turn median is 52.6 ms. Cold first renders after the hits
were 74.9 ms and 57.0 ms, comparable to the 72.4 ms cold ready render. The
repeated pin draws no longer keep the game slow. Route and measurements are in
`debug-tmp/bowling-0001/`.

`clipped-bitmap-fill-demo.swf` now draws two instances of the same tinted
bitmap fill, and `runtime-tests` pins both pixels to `(60,201,235)`. This
covers the transformed-image cache miss and reuse paths.

Validation: runtime-tests pass 2,731 assertions; CTest passes 4/4; the full
fixture suite passes 147 fixtures × 2 engines with zero failures. The Release
runner and runtime-tests targets were rebuilt in `build/` with diagnostics and
scalars off; no Release fixture tests were run.

## 2026-12-23: actionless DefineButton2 input safety

An actionless DefineButton2 could crash on pointer release. The tag parser
recovered an apparent action suffix from button-record bytes and supplied an
unconditional fallback handler when no ButtonCondAction records were decoded.
For the repro fixture, the first button-record byte is `0x0F`: in the Button2
record grammar it means the Up, Over, Down, and HitTest state bits, but in an
AVM1 action block it is the operandless `Less` opcode. Dispatching that
fabricated handler underflowed the action stack.

`Movie::parseTags` now recovers the legacy action block and creates the
unconditioned fallback only for DefineButton (tag 7). DefineButton2 (tag 34)
dispatches only decoded ButtonCondAction records; an empty or invalid list
stays empty. The generated `button2-empty-action-click-demo.swf` and runtime
pin assert both an empty action-set map and two successful press/release
cycles. Before the fix, the runtime pin failed because the parser recovered a
handler, and the dual worker probe exited on the first click with a stack
underflow. Ruffle handled two clicks with no action trace.

The same seeded Shangai Dynasty duel now completes the reported no-open-match
top-right click/re-click and open-match tile re-click; both NSR/Ruffle opcode
windows match (the second click in each route has zero action records).
Validation: fixture generation reported zero validation failures, runtime
tests passed 2,714 assertions, and CTest passed 4/4. The Release runner and
runtime-tests targets are built separately as part of this change.

## 2026-12-22: explicitly map shared audio output to stereo

The Pearl cue requests matched Ruffle and decoded to nonzero PCM, but the live
PipeWire streams had different channel maps. Ruffle opened the default sink
4593 as `float32le 2ch 44100Hz` with `front-left,front-right`; NSR opened the
same sink and format with `aux0,aux1`. `QAudioFormat::setChannelCount(2)` leaves
`channelConfig()` unknown, which Qt exposed as AUX channels. The mixer now sets
`ChannelConfigStereo`, so NSR maps to `front-left,front-right` like Ruffle.

The host `audio-backend-tests` now pins both the two-channel count and explicit
stereo layout. Live PipeWire inspection after the change reports NSR on sink
4593, unmuted at 100%, `float32le 2ch 44100Hz`, `front-left,front-right`; Ruffle
uses the same sink, format, channel map and stream volume. This explains the
inaudible Pearl voice without changing SWF cue timing or gain. Debug and Release
builds pass; CTest passes 3/3 (audio-backend is run separately on the host), the
host audio-backend test exits 0, and the NSR fixture suite passes 135/135.

## 2026-12-22: align streamed audio with block timing

Pearl has a root `SoundStreamHead` before the first displayed frame, but its first
root `SoundStreamBlock` is at zero-based frame 113. Starting the concatenated
stream payload at frame 0 made its music begin with the movie instead of when the
authored blocks began. The parser now retains every block's local frame and
sample count. MP3 blocks stay together while Ruffle's per-frame sample buffer
bridges a missing block; underflow splits a new stream segment, while non-MP3
streams end at their first empty frame. Timeline sound routing starts each
segment at its first block. Ruffle's `StreamTagReader` applies the same buffer
threshold (`../RuffleTrace/core/src/backend/audio/decoders.rs:318-354`), and its
`sound_stream_block` handler starts the stream only while the clip is playing
(`../RuffleTrace/core/src/display_object/movie_clip.rs:4721-4733`).

`sound-stream-mp3-delayed-demo.swf` and
`sound-stream-mp3-delayed-sprite-demo.swf` prove no event is queued at either
stream header or on frames 1-2 and exactly one streamed start is queued on frame
3. `sound-stream-mp3-buffered-gap-demo.swf` pins Ruffle's MP3 buffer rule: a
one-frame gap is bridged when 576 samples remain, while the later underflow
starts a second segment at zero-based frame 4.
`sound-stream-adpcm-gap-demo.swf` pins the non-MP3 rule: the first empty frame
ends its segment, and the next block starts another. On Pearl, the first root
block is frame 113; the NSR worker reports its first three root segment starts
at ticks 114, 189, and 216 (one-based), matching the Ruffle sample-buffer walk.
The Ruffle/NSR first-divergence route still matches 194/194 normalized actions
at frame 17, and the human-Go +17 sound request matches 1/1. A direct later-block
seek is covered by `sound-stream-goto-resume-demo.swf`: frame 2's
`ActionGotoFrame2` targets the `stream-resume` label on frame 3 and plays. Both
workers report stream starts at one-based frames 1 and 3, and their root-frame
scalars agree at frame 3 (the reference worker's pre-READY prime leaves its
global frame counter one ahead on this route). The NSR runtime test checks the
destination event's zero-based `streamStartFrame=2`, then stops at the first
block and resumes at the later block again. The parser indexes segment IDs by
block frame; explicit root and loaded-level gotos may start the segment at the
destination block. `Window::playAudioEvents` builds the decoder input from that
block onward and invalidates the cached/in-flight whole-segment decode for the
voice, so a resumed stream neither replays earlier blocks nor loses a race to a
stale predecode. Debug runtime tests pass 2,671 assertions, Debug and Release
CTest pass 4/4 including the host audio-backend test, and the full 135-fixture
dual-engine sweep passes with 0 failures. Ruffle's current
`StreamTagReader` ignores per-block SeekSamples, so NSR preserves but does not
apply them; that remains open. Probe: `debug-tmp/pearl/audio-validation/duel-stream-goto-resume-frame2-play.probe.txt`.

`StopSounds` had a second gap: it cleared NSR's `activeTimelineStreams`, but
root block routing still allowed a new voice only at the segment's first block
or on an explicit goto. Ruffle clears its audio manager on `StopSounds`, drops
the stale clip stream handle at the next frame boundary, and starts again when
that frame's `SoundStreamBlock` runs (`movie_clip.rs:1557-1561,4721-4740`).
`sound-stream-stop-sounds-resume-demo.swf` keeps all three blocks in one MP3
segment, executes `StopSounds` on frame 2, and pins a restart on frame 3. Before
the change, the dual-worker trace showed NSR only starting at frame 1 while
Ruffle started at frames 1 and 3; after allowing an inactive root segment to
start at any block frame, both traces report frames 1 and 3. Runtime tests pass
2,676 assertions, the focused fixture passes on both engines, and the full
136-fixture dual-engine sweep has 0 failures. Debug and Release CTest pass 4/4,
including host audio-backend. Evidence:
`debug-tmp/pearl/audio-validation/duel-stop-sounds-resume-after-fix.probe.txt`.

## 2026-12-22: quantize AVM1 drag positions at the twip boundary

The 2.25× worker's rounded viewport leaves a sub-twip remainder in the
pointer-derived drag delta. The SWF 6 drop-target fixture therefore ended at
x=199.95 rather than x=200.0, even though the click/drop behavior matched. AVM1
drag start now quantizes its saved pointer offset to the nearest SWF twip, and
drag updates quantize the destination before updating the AVM1 object and
display matrix. Existing worker pointer mapping is unchanged because the
frame-action and release lock-center fixtures pin its Ruffle-compatible 109.95
result. The drop-target and all three lock-center fixtures pass on both engines;
the full 135-fixture dual-engine sweep passes with 0 failures.

The current seeded Pearl duel has no action-trace divergence in the
human-Go/first-divergence window: `human-go-click` is 124/124 normalized
actions, `first-div-at-17` is 194/194, and the frame-17 sound cue is 1/1.
The apparent standalone startup `StartSound` mismatch was a worker-protocol observation, not a missing cue. Ruffle's headless worker logs frame-1 sound before `READY`; NSR queues the frame-0 cue during `AvmSession::open` and returns it on the first `negotiate`/`render` command. The GUI sends that negotiation immediately after `READY`. A startup `shot` (which negotiates and renders without advancing a frame) followed by `soundcmp` reports the same single `start asset=2 syncNoMultiple=0` cue on both engines; the first and second requested frame advances then report zero cues. The startup images match exactly (0/1,555,200 changed pixels). Ruffle's first explicit frame command reports two sequence frames because it primes frame 1 before `READY`, while NSR reports one; that remaining worker sequence offset is separate from cue delivery. This is distinct from the delayed stream-block issue documented above. Repro: `debug-tmp/pearl/first-div-current/duel-startup-cue-audit-flushed.probe.txt`.

## 2026-12-22: root `GotoFrame2` frame-label navigation

Pearl's saved first-divergence route emitted an `ActionGotoFrame2` whose stack
target was a root frame-label string. NSR coerced that string to a number and
did not navigate, so the root destination action was skipped and a child frame
action ran in its place; the associated sound request was also missing. The
root branch in `executeAvm1GotoFrame2RuntimeOperation` now preserves string
targets for `rootNavigation`. With SceneBiasFlag set, it resolves the label
first and applies the offset to the resulting one-based frame. The change is
generic AVM1 behavior; it does not special-case Pearl.

`goto-frame2-root-label-demo.swf` pins root label entry, the resulting frame,
the `Stop` play state, and a destination-script value. It was red on NSR and
green on Ruffle before the engine change; afterward it passes on both engines.
The numeric-string GotoFrame2 control remains green on both. On the Pearl duel,
the frame-17 trace matches (234 raw actions per engine), the frame-17 sound
request matches, and the bot-turn sound comparison is green. Runtime tests pass
2,631 assertions; CTest passes 4/4 in strata-box, and the separate host
audio-backend test passes 1/1. The Release `native-swf-runner` and
`runtime-tests` targets build successfully.
The full fixture sweep covers 135 fixtures × 2 engines and has one remaining
NSR mismatch outside these GotoFrame2 checks:
`avm1-drag-drop-target-swf6-demo.swf` reports
`avm1.clip._root.dragger.x=199.95` instead of `200.0`. Path-qualified stack
strings remain unverified.

## 2026-12-21: Button2 state-child MovieClip playheads

The earlier Button2 state-child path ran a sprite's frame-1 action once but
did not retain a live MovieClip playhead. A multi-frame Up-state child therefore
never ran later frame actions, and nested MovieClips were not bound as part of
its initial entry. `refreshBoundTimeline` now keeps active state MovieClips in
the button's child tree, binds their authored descendants before entry, advances
their playheads on subsequent player passes, and removes them when their state
ends. Their `Stop` affects the child only. `avm1-button-state-child-frame-script-demo.swf`
pins immediate nested entry and the child's next two frame actions;
`avm1-button-state-child-stop-demo.swf` pins the child-local Stop.

The focused fixture runner passes both SWFs on NSR and Ruffle, and the Debug
runtime suite passes 2,625 assertions. The saved Pearl duel still has a separate
late bot-turn first divergence (normalized action 165, `_root.eyes` versus
`_root`, plus one missing sound cue); this Button2 change does not close that
route. Evidence: `debug-tmp/pearl/first-div-current/duel-current.probe.txt`.

## 2026-12-21: avoid repeated stage-subtree walks during timeline refresh

Adobe's display-list section says an unchanged character need not be replaced
each frame (`docs/swf-spec-19.txt:940-941`). Ruffle likewise recurses through
stage membership for add/remove transitions, not as recurring per-frame work
(`../RuffleTrace/core/src/display_object/container.rs:29-85`). NSR's timeline
bind called `AvmObject::setOnStage` on every placement in both refresh passes;
that method re-walked the full descendant tree even when the node's stage state
and stage object were unchanged. It now returns early in that stable case, but
still propagates on membership transitions, stage changes, and provisional-stage
cleanup. A nested timeline-child runtime test pins stage entry, stable rebinding,
and stage removal.

On the same active `destdeux` profile route, two-pass refresh fell from about
52-58 ms to 20.7-23.6 ms after warm-up. The measured `setOnStage` phase fell
from 32-34 ms to 0.46-0.51 ms. The before/after NSR route observations are
identical apart from the run tag. Debug CTest passes 3/3 (the host-audio test
passes separately); the release host-audio test passes 1/1.

## 2026-12-21: desktop EditText typing and Enter ordering

Physical Qt key identity and typed content now travel separately: key events
preserve case-sensitive AVM1 `keyPress` behavior, while printable `QKeyEvent`
text is sent as a `text:` input on press. The editor's default key action runs
after keyboard handlers, so Enter submits only after game scripts can read the
current field value. Selection replacement also inserts over the selected
range even when the editor is in overwrite mode. Runtime tests cover the Qt
event sequence and type-then-Enter submission (`edit-text-demo.swf`); the
destdeux Enter route is recorded under `debug-tmp/destdeux/name-entry/`.

## 2026-12-21: EditText and Button2 instance-name parity in `destdeux`

The longer seeded duel first exposed a 4,096-instance recursive binding cap:
`destdeux` binds 4,199 instances, so later ID 402 actors were shells without
their ID 401 child and frame-1 Stop. The shared timeline bind budget is now
65,536, pinned by `avm1-timeline-binding-budget-demo.swf`. The next trace
divergence came from Button258's Over/Down child: Ruffle dispatches RollOut to
Up and DragOver back to Down after an EditText hover, removing and recreating
the child. NSR now retains per-instance pointer state, rechecks hover after
timeline refreshes, and forces this Up transition past its quiet-rebind cache
so the later Down refresh spends a new handle. The same zero-time input path now avoids rebinding the full timeline for mouse moves that do not change a hovered button, preserving hover transitions without the former input stall. The generated
`avm1-edittext-button-state-cycle-demo.swf` pins that counter behavior, while
the EditText variable/name tests keep `VariableName` scope separate from
display-name metadata. The full 40-second duel matches both normalized opcode
trace windows (20/20 and 16/16 raw records, `first_div=None`); CTest passes
4/4, and the separate Release targets build with the prescribed command.
Residual visual/state comparison remains open at 1.0% changed pixels and
child-order differences; no first trace divergence remains.

## 2026-12-20: SWF 5 local MovieClip target loading

Imported `swf5_to_6_cross_call` stopped at EOF because its SWF 5 root used
`GetURL2` with a placed MovieClip target, which NSR previously ignored.
`LOAD_TARGET` now resolves local target-clip SWFs under the host asset root,
replaces the target's child timeline while preserving its placed instance, and
advances the loaded timeline in its own SWF-version context. Batched frame
advances settle local level and target-clip load tasks before the next player
pass, including the initial pass after startup, so child entry no longer
depends on loader-thread scheduling. The generated target-clip fixture and
imported XML trace pin this handoff. Loaded-clip `_root` access and
member-function invocation preserve the host/clip context across the SWF
5-to-6 call; the complete SWF 5 duel passes all 32 Ruffle-green
fixtures (the four known Ruffle-red cases remain for Adobe review). The imported
XML fixture passes 10/10 repeated NSR runs and the Ruffle/NSR duel; runtime-tests
passes 2,562 assertions. External requests remain disabled. Report:
`debug-tmp/ruffle-import/20261220-072829-888789/report.json`.

## 2026-12-20: SWF 5 root `loadMovie` and `_focusrect` persistence

The final `CallMethod` in imported `focusrect_property_swf5` called
`_root.loadMovie("test2.swf")`; NSR stopped at the unsupported method and the
trace was missing `After load movie: 0`. Root `MovieClip.loadMovie` now sends
local URLs through the existing asset-root-confined AVM1 movie loader. The
loaded level skips the player pass that issued the load, so its first-frame
trace appears once. `_focusrect` is a host-stage property: reads and writes
from loaded-level sessions now resolve through their top-level host session.
The imported fixture passes in Ruffle/NSR duel mode, and the SWF 5 suite moved
from 29/36 to 30/36 (30/32 Ruffle-green fixtures). The full SWF 5 duel and
runtime-tests passed. The current root-load implementation represents loaded
content through the existing `_level1` session machinery; it does not yet
replace the host root timeline in place.

## 2026-12-20: DefineButton2 record transforms and AVM1 context

The imported SWF 5 `button_v5` trace first diverged because a sprite frame
script in a DefineButton2 record saw `_x=0` rather than the authored record
matrix's 71. The synthetic AVM1 frame target now receives the record transform
and the nearest MovieClip parent (`_parent`), while unnamed button instances
bind their `instanceN` member and stringify to their parent target path. A
per-button/record state marker prevents duplicate frame-1 actions when the
placement is refreshed. The exact 18-value `button_v5` trace is pinned in
`runtime_tests.cpp`; its focused duel now passes and SWF 5 improved from 28/36
to 29/36. Three Ruffle-green failures remain: focusrect_property_swf5,
swf5_to_6_cross_call, and swf5_xml_event_handler_context. Later button state
transitions remain unpinned.

## 2026-12-20: DefineButton2 sprite-state frame entry

The SWF 5 `issue_9885` fixture places a one-frame sprite in an active
DefineButton2 Up-state record. Ruffle's `Avm1Button::set_state` initializes a
new MovieClip record child and calls `run_frame_avm1`; NSR rendered that button
record but omitted the child's frame-1 DoAction. Fresh button placement now
runs frame-1 actions for sprite records in the active state with the sprite as
the AVM1 target. `tests/runtime_tests.cpp` pins the two expected `foo` traces,
and the focused imported duel passes. SWF 5 improved from 27/36 to 28/36; the
four remaining Ruffle-green failures are button_v5, focusrect_property_swf5,
swf5_to_6_cross_call and swf5_xml_event_handler_context. Pointer-driven button
state transition lifecycle remains unpinned. The dual-engine fixture suite
passes 122 fixtures and runtime-tests pass 2,545 assertions.

## 2026-12-20: explicit sprite-stream termination and terminal actions

`looping_child_swf5` showed that the declared frame count cannot establish
whether a DefineSprite loops: sprites 22–24 contain two ShowFrame tags but no
End tag, while sprites 19–21 include End and continue looping. `Timeline` now
retains explicit End-tag presence, and the AVM1 child clock stops an unclosed
clip after its last loaded frame. One-frame clips dispatch a trailing DoAction
once; action-only sprites dispatch their frame-0 DoAction when placed. The
imported trace now matches all 141 lines. The NSR fixture harness also counts
the startup frame as Ruffle's first `num_frames` pass, avoiding a one-frame
overrun. Validation: focused `looping_child_swf5` passes; SWF 5 duel is 27/36
(five Ruffle-green failures remain); `runtime-tests` passes 2,544 assertions
and the dual-engine fixture suite passes 122 fixtures.

## 2026-12-18: nested host-root NextFrame destination ordering

The SWF3 fixture `avm1-nextframe-nested-destination-play-demo.swf` places a
parent whose nested child refresh drains the root destination action during
`NextFrame` binding. A destination `Play` must override `NextFrame`'s initial
stop, allowing frame 3 to run and stop. NSR now applies that state before the
bind only for a locally queued destination in the host session; loaded-level
and deferred destinations retain their later state update. This preserves the
recurring loaded-level GotoFrame/Play control. Adobe SWF v19 specifies action
list draining through newly triggered actions (`docs/swf-spec-19.txt:1757-1760`)
and defines the three actions independently (`:1806-1823`); it does not describe
the nested-placement timing directly. C++ runtime tests pass 2,516 assertions.
The 99-fixture duel sweep retains four pre-existing Ruffle-side missing-scalar
failures in `avm1-stopped-destination-child-entry-demo.swf`; the same red set
was verified on the committed runtime. Bin Laden Liquors' first-click trace
reports `first_div=2` only because autogenerated target paths differ: NSR's
`_root.instance5` and Ruffle's `_root.instance7` both resolve to character 62
at depth 20, and the `instance7`/`instance9` targets both resolve to character
74 at depth 38. The second-click and frame-20 opcode windows match. A later seeded,
frame-driven 360-frame gameplay trace also matches completely (`first_div=None`,
12,156 normalized records); both roots end at frame 28 with 361 entries. The
trace's `frame` operation leaves a one-frame startup sequence offset (483 vs
484 processed frames), so it is not suitable for comparing absolute elapsed
clock phase. The earlier `7 vs 1`/`27 vs 21` root-entry claim came from an
unaligned route and is not supported by the current evidence. A time-tick
route also showed different accepted frame totals because its 83.333 ms calls
interact with accumulator phase and Ruffle's five-frame catch-up cap; it did not
establish an AVM1 first-divergence. Keep this game as an open user-reported
playability check, not a demonstrated entry-credit defect.

## 2026-12-17: AVM1 SetProperty `_name` rebinding

Adobe lists property ID 13 as `_name` and defines `ActionSetProperty` as
setting the indexed property on its target movie clip (`docs/swf-spec-19.txt`,
pp. 87-88). Changing `_name` must therefore affect subsequent target-path
resolution. NSR now removes the stale auto-bound parent property, binds the
clip under its live name, and refreshes descendant target paths. The generated
SWF4 `avm1-setproperty-rename-target-demo.swf` passes in both NSR and Ruffle;
it verifies renamed lookup and frame navigation. The Barbjump route now renders
the boy after selection and advances his clip through three SPACE continuation
cycles. RabbitKiller's aligned second-launch trace remains at `first_div=10`.
Validation: `runtime-tests` 2,482 assertions; fixture sweep 89 fixtures x 2
engines with the existing `loaded-level-queued-clone-order-demo.swf` lateClone
red only.

## 2026-12-17: AVM1 sibling mouse-move dispatch order

Adobe's ActionScript 2 reference says `onClipEvent(mouseMove)` runs whenever
the pointer moves (p. 87), but does not define sibling ordering. Ruffle
propagates mouse events through its reverse render list
(`../RuffleTrace/core/src/display_object/interactive.rs:233-251`), which visits
higher-depth siblings first. NSR walked the timeline `QMap` low-to-high, so
RabbitKiller's Level-3 timer at depth 264 ran before Wanze at depth 266. The
emitter-owned `avm1-sibling-mousemove-order-demo.swf` pins the result; NSR now
walks depth high-to-low for broadcast mouse-move events. Its focused duel
passes, and the aligned RabbitKiller second-launch trace is now a 270/270
normalized-opcode match (`first_div=None`, previously 10). The separate
aim-click first-opcode split remains and converges by flight-1. Validation:
`runtime-tests` 2,490 assertions; fixture sweep 92 fixtures x 2 engines, with
the pre-existing lateClone and loaded-level immediate-mousemove reds.

**Original review** `73e1126` on 2026-11-17. The entries below preserve that audit's findings and subsequent dated investigations; they are not all claims about current behavior. Current status for findings resolved since the original review is recorded in the dated update below. The loaded-level visibility regression and one-frame navigation glitch remain separate investigations.

## 2026-12-07: loaded AVM1 level frame-1 action blocks

`ActionPush` (0x96) is a repeated typed-value sequence, not a fixed operand record: each entry starts with a
`U8` type byte and consumes exactly the variant its `docs/avm1-action-catalog.json` entry lists (`0` CSTRING,
`1` FLOAT32LE, `2`/`3` empty, `4` U8 register, `5` U8 boolean, `6` SWF_DOUBLE, `7` UI32LE, `8`/`9` constant
indices), bounded by the outer `ACTIONRECORDHEADER` length. `validateAvm1Operands` in `src/avm1_schema.cpp`
had no branch for that kind-less shape, so every `0x96` inside a loaded level's `DoAction` reported
`action 150 violates its resolved operand shape` (`src/session_avm1_actions.cpp:1208`) and the block stopped
before the level could do anything. With the `repeatUntil` branch landed, `AvmSession::loadAvm1Level` runs the
level's own frame-1 script and the gate keeper `level-goto-lvl3-demo.swf` (loaded as `_level3` by
`level-empty-first-frame-demo.swf`) answers `avm1.clip._level3.currentFrame` 7, `avm1.clip._level3.width` 290
and `avm1.clip._level3.x` 77 three host frames in on BOTH engines, with the pinned empty-display-list rule
intact (`avm1.clip._level2.width` 0). Pinned by the sweep and by a new `runtime_tests.cpp` check on the same
fixture. Validation: `fixture_tests: 51 fixtures x 2 engines, 0 failures`, `runtime-tests` 2146 assertions,
`ctest -E audio` 3/3 (`audio-backend` denied in this container, rerun on the host).

Open half: loaded-level destination root actions now remain queued until the host player's clip-entry pass is
drained. The isolated `host-level-goto-action-reentry-demo.swf` passes on both engines with `_level3.x=77`.
Button2 dispatch now matches exact transition bits, pinned by
`button2-exact-transition-match-demo.swf`; this removes RabbitKiller's duplicate play-button handler. The
seed-13 raw `first_div=1085` is only the `_level0`/`_root` spelling alias. After alias normalization and removal
of the one-shot stopped-level re-entry workaround, the first semantic mismatch is index 1135 (`_root`
`GetURL` versus `_level3` `WaitForFrame`). Runtime-tests passes 2,201 assertions; the full fixture sweep
retains the same three known NSR mismatches. NSR still binds 13 `_level2` children against Ruffle's 15.

## 2026-12-17: loaded child destination actions join an active host action queue

`loaded-level-wanze-timer-clone-order-demo.swf` exposed a button-transition boundary: a destination
DoAction for a clip in a loaded level sat on that level AvmSession's queue until its next advance. The
SWF v19 action-list rules require draining after button state changes and continue draining newly
triggered actions (`docs/swf-spec-19.txt:1757-1760`); Ruffle's `Player::run_actions` drains its FIFO
until empty (`../RuffleTrace/core/src/player.rs:2171`). NSR now routes a loaded child's destination
entry to the parent queue only while a host action block is active. Focused fixture tests pass on
both engines, as do the 77/30 positive control and late-Hase pin. The RabbitKiller reload probe is
unchanged at `first_div=10`, so this isolated fix does not resolve its remaining ordering difference.

## 2026-12-17: one-frame clips stop after their single pass on both refresh branches

## 2026-12-17: placed hidden clips still execute frame actions

`src/avm_session_timeline.cpp` no longer uses ancestor visibility to decide whether a placed clip joins the
frame-script refresh. Ruffle visits the AVM1 clip execution list independently of visibility
(`../RuffleTrace/core/src/avm1/runtime.rs:513-543`); visibility controls drawing and hit testing. The
emitter-owned `avm1-hidden-clip-frame-actions-demo.swf` fails on NSR before the change and passes on both
engines afterward. The aligned RabbitKiller reload route now has no second-launch opcode divergence;
its aim-click split is transient and converges by flight-1. `ctest -E audio-backend` passes 3/3; the
full fixture sweep still has the known `loaded-level-queued-clone-order-demo.swf` lateClone red.

## 2026-12-17: Barbjump follow-up probe

The selection plus three-SPACE route shows the contestants and matching `hopper` frame numbers in NSR
and Ruffle. A longer route advances 751 game ticks and reaches the same retry screen in both engines.
The user now reports the current Barbjump build runs well. The jump screenshot still differs: Ruffle
shows a flying object missing in NSR, and NSR warns that MorphShape 82 has an invalid EndEdges offset.
The asset has not been proven to cause that visual difference; no runtime change was made for it.

## 2026-12-17: one-frame clips stop after their single pass on both refresh branches

The reference's `determine_next_frame_avm1` returns `NextFrame::Same` (which stops the clip) once
`frames_loaded <= 1`; the host refresh branch already froze such a clip while the level-session
refresh branch wrapped it at `(current-1+delta)%total+1` and kept charging `__avm1ClipFrameEntries`
every player frame. Both branches now set `playing false` after the single charge. Measured by the
json sweep: `loaded-level-queued-clone-order-demo` `lateClone.frameEntries` 3 to 2 (reference 2) and
BOTH `loaded-level-late-hase-drain-demo` `lateHase.frameEntries` readings (3/11) to 2 - fixture reds
4 to 1 (only the stage-1 placement-time key emission remains, the fresh-replacement tick-0 skip in
`avm_session_debug.cpp`). `debug-tmp/sweep-x1..7` stays 2439 except the known wanze load-boundary flake.

## 2026-12-16: `_levelN` target resolution and level-load determinism

A bare `_levelN` (and trailing-slash `_levelN/`) `SetTarget` path now resolves to the loaded level root in
`resolveAvm1TargetObject` (`resolvedLevelRoot` bypasses the placed-clip owner guard), matching the reference's
`parse_level` activation path; this parks rabbitkiller's `_level2` via maske's `tellTarget("_level2/"){gotoAndStop("stop")}`
and turns `loaded-level-late-hase-drain-demo.swf` root pins green (frame 2, entry 1, `playing` false). `completeAvm1LevelLoads`
now iterates loaded level ids ascending: the previous `QHash<int>` order made the pending-vs-installed boundary
process-random, which flapped 2 of 6 C++ sweeps at 555 assertions (Wanze recurring pin 11 vs 10); the full sweep is
now deterministic at 2439 assertions 6/6. RULED OUT: synchronous install at the request site and blocking parse
consumption at the completion boundary - both turned the `host-level-goto-action-reentry-demo` inline pin 3 vs 2
and were reverted. Remaining fixture reds are the two queued-CloneSprite `frameEntries` over-drains (lateClone 3 vs
2, lateHase 3/11 vs 2), one rule away from landing per the parked-child/clone-entry model.

## 2026-12-15: loaded-level frame-script ordering

The host and loaded-level frame-script queues now retain their shared player-pass order. The
`host-loaded-level-entry-order-demo.swf` pins a frame-2 loaded-level root DoAction alongside the
child actions: Ruffle runs the host child and existing loaded-level child before the root, then
runs a child placed after the root's DoAction. The resulting `_level3.x=40` passes in both engines.
Runtime ctest passes all four targets; the full 48-fixture sweep has only the same three known
NSR failures (`host-extra-stop-after-nav-demo.swf` and two assertions in
`stop-after-placed-child-demo.swf`).

On the seed-13 exact 1/25-second route, pre-click first-div is 23, and the click slice has a
`_level0`/`_root` target alias difference. The shared player-pass change aligns post-click slices
1–2. Interleaving a loaded root action with newly placed children by root-frame tag order, while
keeping loaded-session navigation behind the child pass, moved slice 3 first-div from 27 to 581.
Tracing the branch at that point showed Level 2's `RandomNumber` had diverged: NSR gave loaded
level sessions independent time-seeded generators, while Ruffle stores AVM1's RNG on the player
context shared by every level (`../RuffleTrace/core/src/context.rs:129` and
`../RuffleTrace/core/src/avm_rng.rs:68`). Loaded sessions now draw from their parent player's
stream. With seed 13, the `HadL_` depths and positions match, and slice 3 first-div moves to 610.
The remaining difference is clone frame-action order and rabbit playhead state; the gameplay check
must wait for that state to align before measuring egg flight and leading the target.
Ruffle walks `clip_exec_list` each player frame and each clip gates its own timeline work on
`playing` (`../RuffleTrace/core/src/avm1/runtime.rs:510-527`,
`../RuffleTrace/core/src/display_object/movie_clip.rs:453-498`).

The stopped-root path also has to drain loaded-level child self-gotos in that player visit. The
committed `loaded-level-rng-loop-demo.swf` exposed that deferred child destinations stayed marked
for a later host root pass, which never occurs while the root is stopped. Appending loaded-level
entries with `afterPlayerPass=false` only in the stopped-root path lets its after-child drain
execute them; the Ruffle-first pin expects four RNG draws after 20 ticks. This phase change leaves
the running RabbitKiller route at `first_div=1048`. Validation: 64 dual-engine fixtures and 2,288
C++ runtime assertions pass.

## 2026-12-05: morph decoding and rendering status

Two high-priority findings from the original review are resolved in the current tree. The shape and morph readers consume curve deltas in field order before constructing points, so their results no longer depend on C++ argument evaluation order. Morph EndEdges now preserve the StartEdges fill orientation for unstyled contours, and matching quadratic control points are interpolated directly and tessellated after the placement transform. Morph hairlines also follow the reference's one-shape-pixel floor; transparent zero-width line colors use the interpolated fill color in the fill draw. These changes are pinned by `morph-curved-gradient-demo.swf` and `morph-color-transform-swf3-demo.swf`, including SnakeMania's verbatim morph payload. Remaining pixel differences on that path are rasterizer edge/tie behavior and a few scorebar scanlines, not the former coordinate, winding, or missing-hairline defects. See [AVM1 and AVM2 audit](AVM1_AVM2.md) and [SWF tag audit](SWF_TAG_AUDIT.md) for
  implementation evidence and limits.

## 2026-12-23: Pearl eye morph edge pairing

JPEXS/FFDec's tag dump identifies MorphShapes 18/19 and their reverse variants 20/21; Sprite 22 (`eyes`) places IDs 18 and 19 at depths 2 and 3. NSR's render trace follows those same `eyes/2:18` and `eyes/3:19` placements during blink frames 28/29. The mismatch was in mixed straight/curved edge pairing and in reconstructing one unstyled EndEdges contour as both a fill and a transparent stroke. NSR now pairs equal-count authored segments by index, synthesizes midpoint controls for line-to-curve pairs, and keeps unstyled fill/stroke paths separate when both styles are selected in StartEdges. Explicitly styled EndEdges retain their prior cross-style line-to-fill behavior.

The generated `morph-edge-kind-pair-demo.swf` pins both the mixed edge kinds and the paired stroke flags. The suite passed 2,689 runtime assertions and all 139 NSR fixture checks. On Pearl, Ruffle's >8-channel-delta count in the face crop fell from 2,046 to 737 at frame 28 and 2,901 to 653 at frame 29; in the right-eye crop it fell from 729 to 442 and 955 to 360. The user approved the corrected frame-29 crop. Source SHA-256, FFDec inspection provenance, and probe paths are recorded in `debug-tmp/pearl/frame10-eyes/morph-window/pairing-note.txt`.

## 2026-12-23: RabbitKiller chicken outline morph

The user confirmed Pearl's earlier morph fix restored the chicken's red comb; the remaining report was an outline that glitched during the chicken morph. A generated fixture isolated the failing case: unequal StartEdges/EndEdges contour counts with an End-only MoveTo across a FillStyle0 contour. Contour-local pairing lost the second moved fill and its outline. NSR now pairs terminated streams in global ShapeRecord order, defers MoveTo boundaries when traversing FillStyle0 edges in reverse, and retains the End-only move's pen offset only for a later Start-only MoveTo.

`morph-fill0-outline-move-demo.swf` pins a fill pixel and an outline pixel; both failed before the change and pass after it. At 650×550 the fixture duel against Ruffle fell from 3,369 to 1,108 changed pixels. A seeded RabbitKiller gameplay capture at the reported chicken route shows the outline and fill; the broader full-screen difference is not treated as a morph-specific measurement. Validation passed: 2,697 runtime assertions, CTest 4/4, 141 fixture assertions on each engine with 0 failures, and a Release build of `native-swf-runner` and `runtime-tests`. Probe report: `debug-tmp/duel-audit/rabbitkiller/current-investigation/duel-chicken-outline-after-fix-keep.probe.txt`.

## 2026-12-23: Whites of Their Eyes loading-title counters

The reported loading title had filled counters in O, A, and D; uppercase G has no enclosed counter. Its MorphShape contours use one fill style, but NSR painted each interpolated contour separately, so an inner contour could not leave a hole in its already-painted outer contour. The renderer now groups fill contours by style into an even-odd compound path, then draws the associated outlines after the compound fill.

`morph-compound-fill-counters-demo.swf` contains three oppositely-wound outer/inner contour pairs and places the shape at morph ratio 32768. Its three outer-fill pixels passed before and after the change; all three counter pixels were red before and background-colored after. The reported SWF has SHA-256 `7a57545d7bf8ea2421d3f93834f6c5b4e87d0bda9d8db04cb7ecb0bb3ddcebd2`. At the same 1440×1080 loading-title capture points, NSR/Ruffle changed pixels fell from 7,326 to 2,898 on frame 1 (0.5% to 0.2%); startup fell 7,486→2,807 and frame 2 fell 7,179→2,913. The residual whole-frame differences are not attributed to the counter fix. Debug runtime tests pass 2,718 assertions; the dual-engine fixture sweep, Debug/Release CTest, host audio test, and Release rebuild are recorded in the validation summary below.

## 2026-12-23: F11 exit from fullscreen

The user reported that F11 entered fullscreen with a loaded game but did not restore the window. Reproduction against `whitesoftheireyes.swf` confirmed `_NET_WM_STATE_FULLSCREEN` appeared on the first F11 and remained after the second. The checkable action lived only in the View menu, which `setRunnerFullScreen(true)` hides. Registering that same action with the main window and setting `Qt::WindowShortcut` keeps F11 active while the menu is hidden and preserves the menu action's checked state.

The same X11 route was rerun after the change: the first F11 added `_NET_WM_STATE_FULLSCREEN`; the second removed it. This is host-window behavior and does not change worker or SWF semantics.

## 2026-12-23 validation

Both Debug and Release `runtime-tests` pass 2,718 assertions. CTest passes 3/3 in both build trees with the audio test excluded; the host `audio-backend-tests` passes separately. The final dual-engine fixture sweep passes 146 fixtures × 2 engines with 0 failures. The Release `native-swf-runner` and `runtime-tests` targets were rebuilt in `build/` with diagnostics/scalars compiled out. The loaded-game X11 F11 enter/exit check passes in both Debug and Release.

## 2026-11-29: mirrored AVM1 transforms

RabbitHunter's right-entry, left-moving rabbits were upside down only after their frame-104
script re-applied `_xscale`/`_yscale`. JPEXS inspection of
`SWF GAMES/Old Swf Fun Games/RabbitHunter.swf` (SHA-256
`eb6ff739e8af8bb0595f2a58521e910ff58bfe8de5c01132a99181a2f1209f05`) showed those placements
are authored horizontal mirrors (`scaleX < 0`, `scaleY > 0`), so this was not a game-specific
sprite issue. Ruffle's `cache_scale_rotation` decomposes such a matrix to rotation 180 with a
compensating -180 axis skew, and its `_yscale` setter rebuilds the Y axis from
`rotation + skew`; NSR used one rotation for both axes and therefore also flipped Y.

The SWFv3 fixture `avm1-mirrored-parent-script-scale-demo.swf` was verified on Ruffle first:
a child at local `(50,50)` under a `-1,1` mirrored parent stays at `x=-25, y=25` when both
scales are set to 50 percent. The fresh-`AvmSession` runtime pin fails on the unfixed engine
(`y=-25`) and passes after the fix. NSR now caches `__timelineSkew` beside the timeline
observation stamps, rebuilds script-overridden matrices from the same decomposition as the
reference in `displayMatrixFromProperties`, applies it to render overrides, dynamic clones and
the bounds chain, and copies it in CloneSprite. The `rhfinal` duel has no transform or opcode
differences; the gameplay capture has 340 shared rabbit transform keys with zero diffs above
`1e-3`. The remaining shared differences are the known stage/child bounds pairs. Fixture sweep
35 fixtures x 2 engines, 0 failures; runtime 2,014 assertions; container CTest 4/4.

## 2026-11-29: SWF4 relative colon variable paths

SnakeMania's root frame-3 script reads `eval("intro:done")` after its named `intro` clip sets
`done=1`. Ruffle resolves that bare colon path against the executing clip, but NSR treated the whole
string as a global variable name, so the intro loop never released and the menu never appeared.
The SWFv4 fixture `avm1-colon-variable-relative-demo.swf` was generated and checked on Ruffle first:
the named child sets `done=1`, the root copies `intro:done` to `observedColon`, and both engines stop
at frame 2 with `observedColon=1` after two `dt=0.034` fixture ticks. The fresh-`AvmSession` runtime pin
failed on the unfixed engine and passes now.

`legacyPathVariable()` in `src/session_avm1_actions.cpp` now takes the right-most `:` separator and
resolves the target side relative to `avm1ExecutionTarget` (or `avm1Root` for a root script). Bare
`clip:var`, `/clip:var` and `../clip:var` all use that rule. Dotted variable names remain globals in
NSR for now; Ruffle's SWF5+ `.` split is a separate semantics audit. No title-specific branch was
added. The frame-0 `dt=0.04167` SnakeMania duel now agrees with Ruffle at root frame 4/menu frame 31
and enters root frame 24 on click; fixture sweep 36 fixtures x 2 engines, runtime 2,017 assertions,
container CTest 4/4.

## 2026-11-29: embedded DefineFont outlines by default

With the intro loop released, SnakeMania's remaining symptom was the `SnakeMania` title painting in a
host font. `NSR_TRACE_TEXT` named the text and reported `outlinesComplete=yes` with
`outlineMode=host-fallback:outlines-disabled`; the only gate was the opt-in
`NSR_USE_EMBEDDED_TEXT_OUTLINES` environment variable. Ruffle resolves `DefineText` glyphs through
`Glyph::from_swf` and renders the authored shape, so a font with a complete outline table is not a
host-font hint.

The generated SWFv3 fixture `embedded-font-default-outline-demo.swf` assigns a triangular outline to
code point `A`. Checked on Ruffle first, it paints the triangle at `(100,100)–(130,126)` in blue;
unfixed NSR painted only a host-font sliver at `(100,70)–(100,99)` (AE 458 against the reference).
`Movie::buildTextCommands` now uses complete embedded outlines by default and reserves host fallback
for runs with genuinely missing contours; a contourless space still counts as authored. The runtime
pin opens the new fixture through a fresh `AvmSession`, checks winding fill and the rendered triangle
pixels, and no longer sets the environment variable.

On the user's SWF (SHA-256 `615ac56b9f707fa722a11f7e8be4eabee28b713a574816d78a5b88411b4ff77d`),
the static title screenshot against Ruffle dropped from AE 3192 to AE 1556; in the title crop the
fixed NSR's 1,980 light pixels are all inside Ruffle's 2,222 light pixels (IoU 0.891, the remainder
is reference antialias coverage), against IoU 0.233 before the change. No title-specific branch was
added. Full regression: 444 generated fixtures, 36 fixtures x 2 engines with 0 failures, runtime
2,019 assertions, container CTest 4/4. The frame-0 `dt=0.04167` menu duel still reaches the same
playheads and game state after the font change.

## Regressions and player differences

| Priority | Current behavior and impact | Reference and discriminating check |
| --- | --- | --- |
| High | **Loaded levels can run invisibly.** A level starts with `displayRequested = false`. Rendering skips it until a successful level navigation. Input and playback can still reach it. A host that only loads an overlay loses its graphics. See `src/avm_session.h` (Avm1LoadedLevel state) and `src/avm_session.cpp` (renderFrame and childNavigation). | With the same `level-stack-root-demo.swf`, the stage pixel at (110,110) is green in build `1cd521f` and in Ruffle desktop after loading. It is red in `73e1126`. Commit `1724b1b` added the gate. The current fixture expects red. Preserve the distinction between a blank authored opening frame and an entire invisible level. Ruffle installs the level on the stage in `get_or_create_level`. [Ruffle AVM1 activation](https://github.com/ruffle-rs/ruffle/blob/6cc7a26a/core/src/avm1/activation.rs) |
| High | **Clone frame execution and nested artwork remain incomplete.** Runtime clones now participate in the regular AVM1 player-frame pass, advance their own playheads, and run the DoAction tags on the frame they enter. The former render-only age override was removed because it advanced nested art without executing its frame actions. A new SWF4 fixture pins per-frame clone actions and x updates. RabbitKiller's `hase_3` now matches Ruffle at frame 1 with 38 entries after the aligned 40-frame probe; the rendered pair still differs by 8.0%, and Level 3 sling/chicken state remains divergent. See `src/avm_session_timeline.cpp` and `src/session_avm1_actions_display.cpp`. | Ruffle registers cloned clips in its AVM1 player list and runs each active clip on player passes. Keep the new frame-entry fixture green; still add a nested stopped-child render pin and verify depth replacement against authored occupants. [Ruffle clone_sprite](https://github.com/ruffle-rs/ruffle/blob/6cc7a26a/core/src/avm1/globals/movie_clip.rs) |
| Resolved | **Curved-edge reads depended on C++ argument order.** The original review found sequential signed fields passed directly to `QPointF`; the shape and morph readers now consume each encoded delta into a local before constructing points. The old source line numbers and probe results above describe the pre-fix revision. | `morph-curved-gradient-demo.swf` pins asymmetric morph coordinates, and `embedded-font-curved-glyph-demo.swf` pins glyph orientation. Fix and regression coverage are described in `SWF_TAG_AUDIT.md`. |
| Resolved, residual rendering differences remain | **Morph EndEdges could lose StartEdges styles or reverse contour orientation.** EndEdges have no style bits; the parser now retains the StartEdges fill0 orientation for unstyled contours. Matching quadratic structures interpolate control points directly and are tessellated after placement. Hairline rendering follows the reference's shape-space floor. | `morph-color-transform-swf3-demo.swf` pins the verbatim SnakeMania id=28 payload and the corrected pixels. A small set of edge/tie and scorebar scanline differences remains; the old RabbitKiller path-count observation is historical and does not establish the current rendering cause. See the 2026-12-05 update above and the morph entries in `AVM1_AVM2.md`. |
| High | **Button visual state belongs to a character ID across the movie.** Every pointer event resets all buttons to Up and then updates the hit definition. Even motion within the same Over state restarts its animation. Multiple placements of a definition share the state. Held movement sets Over even while the pointer is down. See `src/avm_session.cpp:5417`, `src/avm_session.cpp:5476`, and `src/movie.cpp:67`. | Ruffle retains a child at the same depth and character across button states. Leo Button2 190 shares character 59 between Over and Down. A stationary click after hovering for several ticks distinguishes a surviving child playhead from a restarted one. This defect can be investigated independently of deferred navigation scripts. [Ruffle AVM1 button](https://github.com/ruffle-rs/ruffle/blob/6cc7a26a/core/src/display_object/avm1_button.rs) |
| High | **AVM2 type operations silently produce different values.** The interpreter consumes the operand of astype without testing the value. Its istype evaluator only considers object pointers, so a primitive string fails a String test. ABC parsing also discards namespace sets and TypeName parameters while flattening multinames to strings. Distinct property lookups can collapse to one name. See `src/avm2.cpp:3650`, `src/avm2.cpp:6359`, and `src/abc.cpp:85`. | Adobe defines a null result for a failed astype and distinguishes runtime/static multinames. Ruffle tests the actual value against the class. Use incompatible cast, primitive type, and same-local-name/different-namespace cases. [Adobe AVM2 Overview, multinames and astype](https://burgerlib.readthedocs.io/en/latest/avm2overview.pdf) · [Ruffle AVM2 activation](https://github.com/ruffle-rs/ruffle/blob/6cc7a26a/core/src/avm2/activation.rs) |
| Medium | **SOUNDINFO trim units diverge below 44.1 kHz.** The shared mixer treats in/out points as decoded sample indexes. | Ruffle converts the 44.1 kHz timebase to the source rate. A 44,100-unit in-point on a 22,050 Hz source should skip one second. |
| Resolved | **Movie sound cache lifetime.** The window destroys the old mixer and invalidates outstanding decode callbacks on unload and reload. Streams and previews use separate keys. | Reusing a numeric sound ID in a new movie starts with an empty source cache. |
| Resolved | **Transient sprite sound requests.** AVM1 now queues StartSound at the destination even if the clip immediately leaves it. | The six stages in `avm1-sprite-sound-goto-demo.swf` agree with RuffleTrace. Both workers requested all eight wall bounces in the seeded HappyPill flight. |
| Partial | **Stage quality and physical worker scale.** ToggleQuality, _highquality and _quality share stage state. Headless workers default to a 2.25× physical viewport; the live GUI uses the screen device-pixel ratio, capped at that default, unless `NSR_SWBACKEND_SCALE_FACTOR` overrides it. Workers map logical input/resize coordinates at the boundary and keep Low at one sample per physical pixel. Pointer handling converts the actual current physical viewport to stage coordinates for AVM2 events and shares that transform with AVM1 hit-testing and nested EditText focus. | Runtime tests pin 500×350→1125×788, the GUI scale policy, a resized/letterboxed pointer event and click-to-focus on a nested EditText. Nerdhunter headless frames still match Ruffle dimensions; direct framecmp reports 396,974 changed High pixels and 170,579 Low pixels, so exact raster parity remains open. |
| Medium | **AVM1 Not can take the wrong branch in SWF7.** The shared evaluator numerically coerces the value. A nonempty nonnumeric string becomes NaN and Not returns true. Ruffle's version-aware boolean conversion makes that string truthy. Its source also documents a SWF4 return-type disagreement with Adobe. | Compare SWF6 and SWF7 using the same string, then branch on the result. Check both executors using `src/avm1_vm_ops.h`. [Ruffle value conversion](https://github.com/ruffle-rs/ruffle/blob/6cc7a26a/core/src/avm1/value.rs) · [Ruffle action_not](https://github.com/ruffle-rs/ruffle/blob/6cc7a26a/core/src/avm1/activation.rs) |
| Medium | **Clip hover events and ReleaseOutside are conflated.** After the mask bits landed (`src/avm_session_playhead.cpp`: press `0x0010u | 0x0400u`, hover ClipEventRollOut 0x4000 / ClipEventRollOver 0x2000), two clip-event legs remain. (1) The hover dispatch runs only inside `if (event.type == "mousemove" && buttonTarget != pointerButtonTarget)`, so a MovieClip the pointer enters with no Button2 under it never runs its ClipEventRollOver (0x2000) handler, and leaving it runs no ClipEventRollOut (0x4000) handler. (2) CLOSED: both release legs answer their own mask. The press edge stores the ClipAction sets that answered it plus the placement the pointer actually rested on (`AvmSession::pressedClipActionTargets` and `AvmSession::pressedClipActionKey`, `src/avm_session.h`); a release replays the press-recorded sets and dispatches 0x0800 when that key matches the hover at the release point and 0x1000 when it does not, mirroring the reference keeping the object it recorded at press and comparing it with the hover (`../RuffleTrace/core/src/player.rs:1785` `released_inside`). The hit test that answers a release reuses the BOUND placement matrices (`Movie::clipActionsAtPoint` takes the render pass's `frameOverrides` and reports the hovered instance key), which is what lets a dragged instance still answer under a pointer that left its authored box. `avm1-drag-press-release-outside-swf6-demo.swf` (SWF 6, constrained `startDrag` bounds 0,0..200,200, mask `0x1c00`) pins the outside leg: press bumps `v6PressCount` to 1 and clamps x to 200, the outside release bumps `v6ReleaseOutsideCount` to 1 with `v6ReleaseCount` absent, and the instance stays at 200. `avm1-drag-press-release-swf6-demo.swf` (SWF 6, mask `0xc00`, unconstrained `startDrag`) pins the inside leg: dragging to 200,110 moves the instance to 190,100, the release still inside the DRAGGED box runs EndDrag so a following mousemove leaves it at 190,100 instead of chasing the pointer. (3) The load trio in `src/avm_session.cpp` now dispatches Adobe's masks — ClipEventLoad `1u`, ClipEventInitialize `0x200u`, ClipEventConstruct `0x40000u` — where it used `0x4000u` for initialize, which is ClipEventRollOut, so an `on(rollout)` handler used to run once at movie load and an `on(initialize)` handler never did; `clip-event-swf6-init-on-load-demo.swf` (SWF 6, AllEventFlags 0x4200, records at 0x0200 and 0x4000) pins initialize running exactly once at load with rollout silent. Two load-side gaps stay in that row: the reference fires initialize/construct per placement, so a clip instance created after movie load (loaded level, dynamic attach) still gets neither here, and the observed open order runs the header DoAction after that trio, so the DoAction zeroes any counter the initialize handler bumps — the fixture leaves its initialize counter un-zeroed so the read still proves the handler ran, but the ordering itself is still uncanonical. See `src/avm_session_playhead.cpp` mouse dispatch, `src/avm_session.cpp` load dispatch and `src/avm_session_helpers.h` (`buttonConditionMatches`). | Adobe names ClipEventPress 0x400, ClipEventRelease 0x800, ClipEventReleaseOutside 0x1000, ClipEventRollOver 0x2000 and ClipEventRollOut 0x4000 and ties the SWF-6 events to the button state transitions (`docs/swf-spec-19.txt:1342-1376`, `:1377-1380`); the reference engine derives hover from the hit test rather than from a button-state change. `clip-event-swf6-flag-bits-demo.swf` (SWF 6, records at 0x0400/0x0800/0x2000) already proves the press and release legs; the next fixtures must place a clip carrying an on(rollover)/on(rollout) pair with no button under it and a release made after the pointer leaves the clip, each firing its own handler exactly once. |

## Reported games

- **Leo56, SWF3.** Header verification (2026-11-21): the file is `FWS` with version byte `3`, the tag stream starts at body byte 13 after the v1–v3 RECT/frame-rate/frame-count header, and the packed UI16 tag header (`code = header >> 6`, `length = header & 63`, 63 means an extended UI32 length) walks all 273,175 bytes to End after 989 root tags (`debug-tmp/leo56/v3tagscan.py`). The root codes include 26, 28, 32, 34 and 43 and no v3-only `SetRate`/`SetGeometry` code, so this title uses the unified tag-code space and the reference PlaceObject2 reader's field order (no MoveType/CurveFactor byte) matches ours. Timeline-binding observability landed: `NSR_TRACE_DISPLAY_MATCH` (comma list of clip-path substrings) emits scoped `[display.bind]` place/unplace records at the `refreshBoundTimeline` call sites in `src/avm_session.cpp`; the run31 replay shows the authored `bl` teardown — depth 1 id 56 and depth 2 id 52 `t` unplaced at frame 44, ids 53/54/55 never active — already matching the Ruffle
  reference's `remove_depth=1 removed_id=56` and `remove_depth=2 removed_id=52 removed_name=t` plus `Stop` lines, so the fold-away is not bl's authored teardown. Matrix adjudication (2026-11-21): the fold is not a matrix problem. `Reader::matrix()` maps the four MATRIX fields straight through in file order, which is what the reference coefficient layout requires — `swf/src/types/matrix.rs:20-30` names the bit fields as coefficients (`ScaleX`, `ScaleY`, `RotateSkew0` at element [1,0], `RotateSkew1` at element [0,1]) under the point rule x' = a*x + c*y + tx, and QTransform names its own coefficients xx, xy, yx, yy by axis, so the x-to-y slot carries RotateSkew0. A slot swap tried against this regressed asymmetric art while the live title showed no difference either way, so it was reverted; two generated fixtures now guard the axis mapping instead (`matrix-field-order-demo.swf` with both skews and non-unit scales, `skew-x-only-demo.swf` proving an empty RotateSkew0 keeps the x-to-y slot
  at zero). Composition ORDER landed 2026-11-26 (cf14 `avm1-placement-matrix-order-demo.swf`): the
  x/y drift was not a decode or a matrix-selection gap but the multiplication order — Qt's row-vector
  `QTransform` (translation in m31/m32) makes `parentWorld * placement.matrix` scale the PARENT's
  translation by the child's coefficients (13 * 0.8704376220703125 + 2926 = 2937.3157, exactly
  leo56's `@13` answer), while the reference composes local-then-parent for 2939 = 13 + 2926. All
  seven composition sites in `src/avm_session.cpp` now multiply `placement.matrix * parentWorld`
  (bind pass, refresh `worldBase`, dynamicClone re-composition, display-list collect fallback, and
  the render-override inverse `world * inverseParent`); identity and translation-only placements
  are order-insensitive, so only the scaled-under-translated family moved. The live symptom moved
  to playhead and clip lifetime: the run33 replay parks `hol` at frame 1 for long stretches with repeated `unplace ... id=296` bindings while the authored `clipDepth` 51 shape first appears only at frame 15, so whether an absent clip placement inherits the previous definition or cancels its clipped children is the next question the reference must answer, alongside `src/avm_session.cpp` Stop (`0x07`) owner-pause, which is what parks a parent playhead. Instance-handle leg (2026-11-23, landed): the first shared divergence at the duel's first step is the handle an unnamed placement carries, not the fold-away — the reference closes the container packet with `SetTarget { target: "a" }` from base `_level0.instance3` and seeks that child to frame 130 before the first tick, while our side had no name for that placement at all (`SetTarget ../ resolved=undefined character=0` at its depth-1 contexts). NSR therefore gives an unnamed movie-clip instance an `instanceN`
  handle (`__timelineInstanceHandle` in `src/avm_session.cpp`, `avm1InstanceCounter` in `src/avm_session.h`, matched by the child seek in `src/session_avm1_actions.cpp`) that is kept separate from the authored `__timelineInstanceName` and `name`, because auto-naming those regressed the nested frame-zero sound fixture's exactly-once assertion; worker debug state now reports unnamed instances under their nested `_root.instanceN.child` path. `avm1-unnamed-instance-handle-demo.swf` and `avm1-unnamed-parent-hop-demo.swf` pin the handle and the `../` hop. The numbering rule follows the reference rather than Adobe canon: the reference names every unnamed display object from one counter at ADD time (`../RuffleTrace/core/src/display_object.rs:2818-2824`, `set_default_instance_name` in every display object's `on_add`), and NSR now numbers every timeline instance its binding walk creates — shapes included — with the handle assigned at an instance's FIRST PLACEMENT in `refreshBoundTimeline` rather than at
  bind time, so leo56's unnamed container answers `instance3` like the reference's `_level0.instance3` instead of a bind-time `instance258`; the debug-state walk also reports only placed instances (the reference walks the live render list), and the reference worker was widened rather than NSR narrowed — the reference's debug walk answers only `as_movie_clip` nodes, so `../RuffleTrace/core/examples/avm1_debug_worker.rs` now emits the same transform fields (`visible`, `x`, `y`, `scaleX`, `scaleY`, `rotation`) for non-clip placements, the playhead pair staying on clips, which keeps the drag fixture's dragged-shape `x`/`y` readable through debug state and lets the two key sets intersect instead of one side reporting 239 keys against the other's 804. ClipDepth-definition rung (same day, d14): a PlaceObject2 carrying the ClipDepth flag (0x40) defines a clip region, not a display-list child — `Placement::clipDepthFlag` in `src/movie.h`, set in `src/movie_tags.cpp`, skipped by `bindTimeline`
  in `src/avm_session.cpp` — so the definition gets no handle, no scalars and no render slot and consumes no add-order number (`avm1-clipdepth-not-a-child-demo.swf`); the mask itself stays unimplemented (clipped children currently draw unclipped). d14 still shows three top-level unnamed containers on our side (`instance4`, `instance23`, `instance25`) against the reference's one (`instance3`), so the root placement-SET divergence is not clip definitions — it is the next forward question. `avm1-unnamed-instance-numbering-demo.swf` pins the shape-before-sprite numbering and `avm1-add-order-instance-naming-demo.swf` pins that a sprite placed only from frame 2 on carries no handle before its placing frame and takes `instance4` after (the two shapes inside the frame-1 sprite's own timeline consume 2 and 3). The step-1 duel rung (`duel-d8.probe.txt`) went from `instance5.x/y` and `instance7.playing` false differences to `shared-diff=0`; `shared-keys` is still 0 at d11 because the two engines sit
  at different root frames by then (the entry-playhead divergence), which is the next forward rung's question. The saved fast route in `debug-tmp/leo56/fast-authored-route.py` reaches the bedroom, teeth and cave on both independently built revisions. Seven settled PNGs and 70 additional images taken before, during and just after eight clicks matched byte for byte between `1cd521f` and `73e1126`. The seven settled images differ by only 5–9 RGB pixels apiece from the archived November 14 images. Those old images do not cover every press. Both tested revisions contain the large November 16 batch. Button naming and the always-answered bounds pair (2026-11-24, d36/d37): the ids NSR left nameless at the duel's step 1 (190, 72, 63, 66, 69, 74, 80, 83) are DefineButton2 characters, and the reference names AVM1 buttons UNCONDITIONALLY (`../RuffleTrace/core/src/display_object/avm1_button.rs:275`, unlike the shape/text variants' `is_action_script_3()` guard at `graphic.rs:302`), so NSR's
  first-placement gate now covers `movie->buttonRecords` too — leo56's depths 71/73 answer `instance16#71`/`instance5#73` on both engines (`avm1-unnamed-button-instance-naming-demo.swf` pins an unnamed button taking a number while answering no playhead pair). The bounds pair is answered for EVERY placed instance: the reference answers `node.bounds(BoundsMode::Script)` and reports 0 for an empty child list, so NSR no longer omits `width`/`height` when its static walk comes back empty (leo56's `ausg`, `bl`, `buch`, `display`, `es`, `grr` answer 0 at their current frames). d37 step 1: `shared-keys` 882, nsr-only 198, ruffle-only 175, `shared-diff` 124; the open diffs, in order, are the counter ORDER (a button's BUTTONRECORD children are instantiated when the button is ADDED, so numbers interleave parent,child against NSR's descend-after-sibling order), the root scalars (`avm1.clip._root.*` against our `avm1.root.*`), the removed instances NSR still reports at tick 470, and the
  per-instance x/y drift of 0.08–1.23 px on `instance3#1.@13/@14/@15/@16/@66`. Depth-first add
  order landed at d38 (2026-11-24): the corrected tag scan shows ids 64/67/70/75/85 are sprites
  whose timelines place the buttons 63/66/69/74/80/83, and the reference instantiates a clip's
  frame children while ADDING the clip, so its names interleave parent,child (64→instance5,
  63→instance6, …, 190→instance16). `refreshBoundTimeline`'s `numberPlacedSubtree` numbers a
  first placement's own-frame children before the sibling sweep continues; the re-cut
  `avm1-unnamed-button-instance-naming-demo.swf` pins sprite→instance1, nested button→instance2,
  next sibling→instance3. d38 step 1: `shared-keys` 1022, nsr-only 58, ruffle-only 35,
  `shared-diff` 125; the open diffs are the root scalars, the removed instances (and the
  one-number shift at depth 71 behind that lifetime rung), and the same x/y drift. The root
  answers the canon field set at d39 (2026-11-24): the reference's debug walk starts at the
  root display object, so `AvmSession::debugScalarState` emits `avm1.clip._root.` with the same
  canon set every placed instance gets — untransformed defaults where the AVM root carries
  none, and the playhead pair because the root IS a movie clip. The root's bounds pair first answered
  the header RECT and d45 proved that wrong (leo56 `_root.height` 400 against the reference's 789.1),
  so the pair now answers the CONTENT union (2026-11-25, d46-d52): `refreshBoundTimeline` unions the
  placed children's active-frame `characterBounds` through their placement matrices at every refresh
  in `src/avm_session.cpp`, quantized to the integer-Twips grid the reference unions on (its 789.1 px is
  15782 twips exactly). `alpha-transform-demo` now matches at 40×40 (d49), and the reentry fixture's
  assertion moved from the RECT 650×550 to the content pair 0×0 (that display draws nothing). d52 step
  1 leaves `_root.height` 789.05 against 789.1 — the last twip sits behind the same x/y drift rung
  (`instance3#1.@13` x/y are 1.7 twips low), not behind the bounds model. d39 step 1 `shared-keys`
  1035, ruffle-only 22, nsr-only 58. The ancestor-seek descent rung landed (2026-11-25, d40):
  `refreshBoundTimeline`'s descent reused the bind pass's stale `childTick`, so a clip whose playhead
  a SetTarget seek moved AFTER that pass re-entered its PRE-seek frame and replayed that frame's
  entry actions — a frame-1 `Stop` re-stopped the seeked clip and froze every remove behind it.
  The descent now reads an explicitly-seeked child's own post-seek playhead (`currentFrame`) instead
  of the bind-time tick, and `childNavigation` stamps the seek's own tick as the child's
  `__timelineLastSessionTick` (the +1 froze one tick of every seeked clip's playback — the depth-71
  one-number shift sits behind the same lifetime rung, not behind the seek). Pinned by
  `avm1-ancestor-seek-stop-reentry-demo.swf`: a stopped clip seeked by its ancestor keeps advancing
  (frame 4, playing) at tick 6 across the root's re-seek loop. d40 step 1 (`--upto 1 --raw-keys
  --ignore-opcode 0x8a`) is UNCHANGED at `shared-keys` 1035, nsr-only 58, ruffle-only 22,
  `shared-diff` 127 — leo56's step-1 state does not cross this rung, so the removed-instance
  lifetime rung (`instance1#2.b#1.@1`, `instance2#5.@1`, `bl#67.t#2.@1` still reported at tick 470)
  and the extra `Stop` for `_root.instance3.a` remain the open forward question. Container CTest
  4/4 green, 1,841 runtime assertions over 362 fixtures. Evidence in `debug-tmp/leo56/duel-d40.probe.txt`.
  The placed-child entry gate landed (2026-11-25, d41/d42): `bindTimeline` attaches every authored
  placement at load, and the refresh's child frame-script block had no placement-age gate, so a clip
  placed beyond frame 1 ran its frame-1 actions — a `Stop` included — at startup in ROOT context,
  pausing the session and freezing the root one tick behind (the family behind the extra `Stop` and
  the frozen `@1` removes). The script block now requires `__timelinePlayheadStarted` — set only when
  the placement's age (`localTick >= placement.birth`) has reached its placing tick — so the entry
  waits for the placement's own playhead. `avm1-placed-child-entry-defer-demo.swf` pins it: the
  reference's placing-tick stream is `Stop, SetTarget, GotoFrame, Play` and ours now leads with the
  same four opcodes (`duel-e6`, opcode-first-diff moved to the child's post-seek wrap); the runtime
  assertion holds the root advanced (frame 5, playing) with the child stopped at frame 1 by its own
  entry at tick 4. d42 step 1 (`--upto 1 --raw-keys --ignore-opcode 0x8a`) is UNCHANGED at
  `shared-keys` 1035, nsr-only 58, ruffle-only 22, `shared-diff` 127 with the opcode diff still at
  34 — leo56's `a` Stop is the SEEKED-placement variant (the container seeks the fresh clip on the
  next frame, so the entry must lose to the seek), the next forward rung. Container CTest 4/4 green,
  1,842 runtime assertions over 363 fixtures. Evidence in `debug-tmp/duel-audit/entry-defer/duel-e6.probe.txt`
  and `debug-tmp/leo56/duel-d42.probe.txt`. The opcode-34 rung landed (2026-11-25, cf10-cf12): the
  reference's frame-66 `GotoFrame frame: 0` re-entry runs the destination frame's ENTRY only AFTER
  the same DoAction's `bl` seek (`ruffle-d42` lines 597-604), and the n1 duel showed the reference
  keeps the intermediate frame OUT of the render (room2 goes 1→3), so the entry is neither inline at
  the GotoFrame nor deferred to the next refresh — it queues into `avm1DeferredClipFrameEntries` and
  drains at the end of the seeking action-record sequence (the `ActionExecutionGuard` finish, 16-level
  cap), while the destination frame's PLACEMENTS still install in the goto pass. The same fixture
  (`avm1-reentry-order-after-seek-demo.swf`, SWF 6) pins the root-Stop pause half: ActionStop is 0x07
  (`docs/swf-spec-19.txt:1823`; 0x06 is ActionPlay), a root Stop freezes only the root playhead, and
  the advance loop must NOT break on a Game pause — the old `if (paused) break;` dropped the remaining
  ticks of a multi-tick advance, freezing placed clips at the Stop tick against the reference's
  `enter_frame` recursion that gates only its own `run_frame_internal`. `runtime_tests.cpp` asserts the
  re-entry tick reads the entry's seek (child 3) over the DoAction tail's (5), with the root stopped.
  Container CTest 4/4 green, 1,849 runtime assertions over 365 fixtures. Evidence in
  `debug-tmp/duel-audit/entry-defer/duel-cf10.probe.txt`, `duel-cf12.probe.txt` and
  `debug-tmp/duel-audit/n1/duel-n1.probe.txt`. The seek-back re-entry rung is pinned as MATCH (2026-11-25, cf9):
  `avm1-seek-back-reentry-demo.swf` (SWFv3) now loads cleanly — the sprite ShowFrame counts and the root
  frame count match the authored streams, so the open gate no longer rejects the movie as incomplete — and
  duel-cf9i shows both engines emitting the same 18-opcode stream: m's frame-1 entry seeks the shared c and
  plays it, m's frame-4 entry opens with `Stop` (the reference ends that DoAction's record sequence there, so
  the entry's trailing `SetTarget c`/`GotoFrame 4`/`Play` never run and c keeps the frame-2 answer), k's frame
  5 seeks m back to frame 1, and m re-enters and re-stops at 4 — the third `Stop` record, mirroring leo56's
  `bl` tail at the ruffle-d52 step-1. `runtime_tests.cpp` pins m stopped at 4 with `playing` false at tick 9;
  The uniform +1 playhead behind cf9i (nsr 10/10/3 against 9/9/2) was the REFERENCE WORKER's missing
  load frame, not an engine difference: the headless worker's autoplay only sets the run state, so its
  frame 1 ran on the first tick while nsr warmed frame 1 at load. The worker now runs frame 1 once
  before READY (`../RuffleTrace/core/examples/avm1_debug_worker.rs`, one exact frame duration via
  `player.frame_rate()`), and the cf9 ladder duel (cf9n, per-tick dumps) is MATCH at every step with
  `shared-diff` 0 — c answers 2 on both. Suite green, 1,852 runtime assertions. Evidence in
  The same-frame seek of a FRESHLY placed grandchild (the leo56 step-1 opcode-34 family) is pinned
  as MATCH by `avm1-seek-fresh-grandchild-entry-demo.swf` (SWFv3, cf10): the container places `m`
  and, in the SAME frame's DoAction, seeks `m` to 2 and `m/c` to 3 — the placement's frame-1 entry
  loses to the seek, the destination frame's placements still install (so `c` exists), and the
  destination frame's ENTRY runs in the same pass (`c`'s frame-3 entry Stop; duel-cf10c MATCH at
  every step). `runtime_tests.cpp` pins `c` stopped at 3 at tick 5. d53 step 1 (first duel after
  the worker prime): shared-keys 1035, shared-diff 127, nsr-only 60, ruffle-only 22 — the tail
  near-diff is still one missing `Stop` for `_root.instance3.bl.t` (nsr 51 opcodes against 52), so
  the leo56 miss sits behind the removed-instance lifetime / placement-birth stamp, not behind the
  minimal seek shape. Suite green, 1,854 runtime assertions over 367 fixtures.
- **Removed-instance subtree lifetime (cf15, landed 2026-11-26).** RemoveObject (tag 5) and RemoveObject2
  (tag 28) take the placement AND its whole attached subtree off the display list; the refresh never
  descends into an unplaced child, so a stale-placed grandchild kept answering on the debug surface
  long after its parent left the stage (leo56's `b` removed at instance1 frame 40 left `b#1.@1`
  reporting for hundreds of ticks — 60 nsr-only keys at d70). `Movie::parseTags` now records the depth
  each remove tag addressed per frame (`Timeline::removedDepths` in `src/movie.h`, filled at the tag-5/28
  branches in `src/movie_tags.cpp`), and `refreshBoundTimeline`'s three unplace sites (the cache sweep,
  the `activePlacementDepths` fast path, the visitPlacements miss) cascade through `unplaceTimelineSubtree`
  ONLY when the parent's CURRENT frame authored a remove at the placement's depth — `timelineDepthRemovedOnFrame`
  reads the depth off the instance key's last segment (`depth:id:nameLen:name`). The gate is the discriminator
  the traces forced: cf10's seeked `m` and cf15's removed `c` both fire at the same site, but cf10's absence
  is a transient (a stale refresh frame / a seeked re-placement) whose descendants are about to be re-placed,
  and cascading there reset `c`'s playhead and regressed the cf10 pin; cf10 keeps the node-only unplace.
  cf15 `avm1-removeobject2-subtree-lifetime-demo.swf` (SWFv3) pins it: root places `b`, `b` frame 1 places
  `c` at depth 5 (which places `d` inside), a root DoAction seeks `b` to its own frame-2 RemoveObject2 —
  `b` stays placed, `c` and `d` both lose their placed flag, `d` only through the subtree walk. d71 step 1
  (`--upto 1 --raw-keys --ignore-opcode 0x8a`): nsr 53 / ruffle 53, opcode-first-diff none, shared-keys 893,
  shared-diff 90, nsr-only 60 → 27 (the removed-instance keys gone; the 27 left are the depth-71 `instance17`
  vs `instance16` shift plus the `avm1.root.*`/`ACTIVATED` set), ruffle-only 22. Suite green, 4/4.
- **Transient navigation rendering.** At (310,200), button 190's authored press sends `bl` to frame 1 and its owner to frame 112. The current worker shows “HUNGER!!!” immediately on down/up, gone at +100 ms (one authored frame). Button 195 at (310,244) also changes the bubble between input and the following tick. The worker processes input with `advance(0)`. Child navigation refreshes its display subtree with AVM1 frame scripts disabled (`src/avm_session.cpp:2827`). The GUI can request a render before the next simulation tick. The recorded press/release snapshots expose that interval. The headless Ruffle worker took the same bedroom navigation input. Its 30 fps recording of button 190 shows Leo moving without the transient bubble. Button 195’s destination script explicitly resets the bubble. The tested Leo mismatch is reproducible. Whether it accounts for every reported flash in both games remains open.
- **RabbitKiller, SWF4.** The user confirms the upside-down rabbits are fixed and reports the same transient click glitch, missing chicken artwork, too many rabbits and missing rabbit animation. Captures cover the menu press/release, gameplay shot and subsequent updates. The earlier build composites the preloaded levels over the menu, so a whole-frame difference there cannot isolate the chicken. Inspect the sign's morph and gameplay clone lifecycle independently of the press interval. Existing JPEXS 26.4.0 exports identify sign 108 and the authored rabbit spawn/remove scripts.
- **I-Pong, SWF4.** The user reports a fast countdown and occasional long respawn. The wall-clock GetTime and the frame accumulator are separate clocks. The root also sends the loaded sound level to the ready label. The GetTime test establishes increasing milliseconds and save/restore continuity. Neither that test nor the paddle-crossing benchmark measures loss-to-respawn wall time. Match a real loss, animation frames, ready cue and ball reactivation at 1× before assigning the delay to either clock.
- **BeTheSlayer.** The latest user observation is that the game runs and looks fine. The archive contains both `17.swf` and `(game)-betheslayer.swf`. Historical notes about Skip remain tied to their build and path.

## Coverage of the current implementation

| Implementation | Audited path and remaining compatibility limits |
| --- | --- |
| FlashLite (`streams`, `swf`, `bitmap`, public header) and standalone `src/inspect.cpp` | Expansion and outer tag boundaries precede interpretation. Format tests exercise FWS/CWS/ZWS, truncated prefixes, row stride and palette checks. The Makefile inspector has a separate FWS/CWS reader, rejects FWS trailers, and cannot open ZWS. The Qt runner uses FlashLite. |
| SWF reader, dictionary, timeline, rendering, fonts, text, bitmaps, filters, video (`reader.h`, `movie`, `filter`, `text_editor`) | Reconciled all 70 Ruffle tag IDs with the existing dispatch ledger. Four standard codes are explicitly unsupported. Static text retains glyph runs, asset metadata can survive partial rendering, and unsupported video content can produce placeholders. Placed glow and shadow use fixed parameters and blur approximates scaling. Shape masks ignore non-shape mask characters. DefineEditText's multiline Return path bypasses maxLength in TextEditor. [Tag ledger](SWF_TAG_AUDIT.md) · [Ruffle filter reader](https://github.com/ruffle-rs/ruffle/blob/6cc7a26a/swf/src/read.rs) |
| AVM1 catalog, generator, seven schema profiles, action decoder, shared instruction/value headers, root and nested executors | Validated all 256 byte values and regenerated all seven profiles; regeneration synced the SWF 4 Call disposition and removed the duplicate inherited SWF 6 Enumerate2 row. Catalog classifications are 82 implemented, 21 bounded/ignored and 153 unknown. SWF versions above 7 use the legacy record reader. AVM1 variable lookup keeps display instance-name metadata out of script scope while allowing an explicit same-named script binding; the EditText and `destdeux` probes pin the distinction. Runtime dispositions and correct record lengths alone cannot establish coercion, callback context or observable stack effects. [AVM1 and AVM2 ledger](AVM1_AVM2.md) · [Shared VM ledger](VM_REFACTOR.md) |
| ABC reader, AVM2 interpreter, built-ins, LLVM native compiler | Followed constants, multinames, traits and method bodies into interpreted and numeric native dispatch. The native subset rejects exception handlers and limits argument types. The LLVM lowering initializes all numeric local slots, including slot 0, to zero before assigning parameters. A receiver read outside its recognized scope preamble can therefore present a numeric zero. Also, urshift routes its unsigned result through the signed result helper. Compare -1 shifted unsigned by 0 against 4294967295. The runner defaults to compilation and restore opens with default options, despite the roadmap's request to avoid LLVM. [Adobe AVM2 Overview](https://burgerlib.readthedocs.io/en/latest/avm2overview.pdf) |
| AvmSession, stage, navigation, timers, save/restore | Per-level sessions, root and child playheads, display overrides and input handlers have different lifetimes. The scheduler's process-global callback registry retains callbacks after cancel/clear. A token without a reconstructable callback becomes a no-op on fresh-process restore. Save also pauses the worker's authored timeline and can affect subsequent play. A state round trip in one process does not demonstrate timer callback restoration in another. |
| Qt shell, display, text input, worker client/server | The canvas maps fitted-frame coordinates to the stage. Qt key events send the key number, omitting typed text and modifiers even though session and protocol support them. Queued coalesced pointer motion at the widget can arrive after a newer press/release. Protocol tests cover framing and status. The Qt surface and worker timing paths need separate coverage for events between displayed frames. |
| Sound extraction, event/stream queues, mixer and platform decoding | PCM and ADPCM use local decoding. Platform-decoded formats enter the same PCM mixer for events, streams and previews. A Bomberman replay logged music 155, bomb 53 and explosion 85 in that mixer. Worker cue comparisons measure requests only. |
| Local asset loading, runnable manifests, generated worker and source/bytecode cache | AVM runtime resolver callers explicitly disable network requests. Source digests and ABI checks guard manifest reuse. The copied worker itself is refreshed using file modification time. An older binary with a newer cached worker can therefore run the wrong engine during GUI comparisons. The historical comparison here invokes each worker executable directly. |
| Library, logger, build scripts and development tools | Core units are split by tag/opcode group under one `nsr_core` source list and behavior is unchanged: `src/movie.cpp` (465) keeps the button hit-test, bounds, load and reference-validation members, the SWF tag stream decoder moved whole into `src/movie_tags.cpp` (1,962) with `Movie::parseTags` kept intact at 1,513 lines as its logical section, and `src/movie_shape.cpp` (724) owns shape, morph and glyph decode behind the internal `src/movie_decode.h` contract those units share, while `src/movie_draw.cpp` (890), `src/movie_text.cpp` (335) and `src/movie_avm1_lower.cpp` (461) sit beside them, so `movie.h` stays the only public contract and `src/movie_decode.h` (49) the only added one; The session runtime's file-local helpers (AVM1 opcode profile scope, loaded-movie sound merge, input key decoding, AVM1 math and editable-text resolvers, timeline matrix and property helpers, binding-record emitters and the trace cap) moved into the inline helper module `src/avm_session_helpers.h` (386 lines), following the shared VM headers' pattern so `avm_session.h` stays the runtime contract; `src/avm_session.cpp` is at 2,150, back under the ceiling, with `src/avm_session_playhead.cpp` (825) holding `advance`, `gotoLabel`, `save` and `restore` whole and `src/session_avm1_actions.cpp` (2,943) holding `executeActionRecords` whole as the one deliberate exception — an opcode host that large belongs in a single unit, since splitting inside a member would add hot-path indirection rather than remove lines. `src/avm2.cpp` (7,530) is the engine unit left to split into at least four AVM2 tag/opcode units. Library discovery scans configured SWF directories. Logging and inspection are host services. CMake builds the Qt runtime and the portable library separately. The standalone Make target has a different inspector contract. The corpus scanner calls `--inspect` once per path. The downloader is a separate acquisition utility. No game acquisition was needed for this audit. |
| Verification infrastructure | The format and runtime suites, backend test, worker-protocol script, fixture generator, existing tag/action ledgers and corpus scanner exercise different boundaries. Tests asserting non-null renders, point counts, or a changed playhead admit visually wrong output. Main gaps for these findings are per-frame pixel comparisons, authored input sequences, and observation of actual mixed samples. |

## Reproduction and validation

- Fedora Release Ninja build succeeded. CTest passed all four suites with host audio access, including 1,716 runtime assertions. The sandbox-only audio run timed out with a PulseAudio permission error.
- Container (strata-box) Release Ninja build into the gitignored `build-container` tree succeeded on 2026-11-22 and `QT_QPA_PLATFORM=offscreen ctest --test-dir build-container --output-on-failure -E audio-backend` passed 3/3 targets (`runtime` 2.52 s, `worker-protocol`, `swf-format`) over the 346 generated fixtures, including `clip-event-nested-chain-demo.swf` and `clip-event-nested-chain-swf5-demo.swf`. Later on the same day the SWF 6+ dispatch masks and the load-trio masks landed with `clip-event-swf6-flag-bits-demo.swf` and `clip-event-swf6-init-on-load-demo.swf`, taking the corpus to 348 fixtures with the container still 3/3 green (`runtime` 2.19 s). Also the same day the Adobe SWF-8 retirement of ImportAssets (57) landed in `src/movie_tags.cpp` with `import-assets-swf8-ignored-demo.swf` and `import-assets-demo.swf` re-pinned to SWF 6, taking the corpus to 349 fixtures with the container still 3/3 green (`runtime` 2.48 s, 1,786 runtime assertions). `audio-backend` is excluded in
  the sandbox and was not run there; rerun it on the host before claiming anything about it.
- 2026-11-23 (strata-box container): the AVM1 `instanceN` counter landed as MOVIE-CLIP-ONLY, proven at the reference's own naming site — `set_default_instance_name` instrumented in `display_object.rs:2818` prints every assignment, and over 470 leo56 ticks the named ids are exactly 0 (root), 10, 21, 234, 61, …: the root's frame-1 shape and clip definition consume nothing, and the container (id 234) is `instance3`, the third clip instantiated. `movie_clip.rs:2765` names in `post_instantiation`; `graphic.rs:302` names only for AVM2 movies, so AVM1 shapes/texts stay nameless and their debug paths collapse onto the parent's. NSR gates the first-placement handle on `movie->sprites.contains(id)` and reports every placed instance (collapsed path when nameless); the reference worker widened to answer `alpha`, `characterId` and script `width`/`height` (`BoundsMode` re-exported in `core/src/lib.rs`). `avm1-unnamed-instance-numbering-demo.swf` and `avm1-add-order-instance-naming-demo.swf`
  re-pinned; container CTest 4/4 green, 1,823 assertions over 357 fixtures; duel d15 step 1 `shared-keys` 0 → 178 with both sides naming `_root.instance3.a`. Evidence in `debug-tmp/duel-audit/DUEL-AUDIT.md`.
- 2026-11-24 (strata-box container): the debug surfaces on both sides now carry a `depth` scalar — the reference worker's `emit_clips` emits `node.depth()` (the DisplayObject trait accessor) and NSR's `AvmSession::debugScalarState` inserts the placement depth from the instance key — so the collapsed-path collisions (a nameless child sharing its parent's debug key) read their real winners instead of the last writer. Duel d18 step 1: `shared-keys` 195, and `_root.instance3.a` shows ours as id 185 at depth 5 against the reference's id 131 at depth 15; underneath, the reference's `a` clip (189) sits at frame 130 with its load-time `SetTarget "a"` + `GotoFrame 129` seek applied while ours sits near frame 1 — the child-seek rung (`childNavigation` moving the session tick instead of the instance playhead for a same-session child) is the next forward rung. Container CTest 4/4 green, 1,823 assertions over 357 fixtures. Evidence in `debug-tmp/duel-audit/DUEL-AUDIT.md`.
- 2026-11-24 (strata-box container): the d18 `StopSounds` rung closed as an ENTRY-ORDER landing, not an opcode gap. The reference enters a clip pre-order — bind its placed children, run that clip's frame action, then descend into the children — while NSR ran the subtree first (post-order), which both delayed a container's own `StopSounds` and hid its own children from a `SetTarget` seek authored in the same frame. `AvmSession::refreshBoundTimeline` now binds every child, runs the clip's own frame scripts (the `runScripts` parameter carries the caller's `placed && objectVisible` gate), then recurses through a recorded `pendingRefresh` pass; the tick's first refresh in `src/avm_session_playhead.cpp` binds with `executeFrameScripts=false` so the root's own scripts precede placed clips, and `childNavigation` runs destination-frame entry actions only for a self-goto — an ancestor-authored seek just moves the child's playhead, with the `__lastAvm1FrameScript` marker keeping the regular refresh from
  re-entering the destination frame in the same tick. Pinned by `clip-entry-order-demo.swf` (the parent's StartSound cue 7 must precede the placed child's cue 8). The Move-flag hypothesis was tested and REJECTED the same day: `docs/swf-spec-19.txt:974-986` states Move+HasCharacter REPLACES the depth's character, and the reference's `read.rs:1929-1937` maps it to `PlaceObjectAction::Replace`, so the existing `replace-depth-demo.swf` stays canon and `src/movie_tags.cpp` is unchanged. Duel d26 step 1: opcode streams agree through index 27 (was 6); the next diff is one extra `Stop` for `_root.instance3.a` at index 28 (nsr 54 against ruffle 52), tied to the holo-subtree playhead churn of the (e) rung. Container CTest 4/4 green, 1,827 assertions over 360 fixtures. Evidence in `debug-tmp/leo56/duel-d24.probe.txt`…`duel-d26.probe.txt`.
- 2026-11-24 (strata-box container): the Move+HasCharacter REPLACE semantics landed in `src/movie_tags.cpp` (the earlier rejection was of the INVERSE hypothesis — inheriting the old placement's fields is what produced the phantom): a Move-flagged PlaceObject2 WITH a character ID removes the depth's character and places a FRESH one (`docs/swf-spec-19.txt:982-983`, the reference's `replace_with`), so the tag's own Name is the only name and the birth restarts; `placeobject2-replace-drops-name-demo.swf` pins that a nameless Replace at a depth whose prior placement was named `a` leaves the new character unnamed (frames[1] id 2, empty `instanceName`). The `clip-entry-order-demo.swf` observability also closed the same day: `SetTarget ""` restores the DoAction's own timeline, not `_root`, so the fixture's parent/child scripts now use `_root.`-qualified `setVariable`/`getVariable` names and the split globals (`x` set by the parent before the placed child copies it) prove pre-order entry. Duel
  d27 (`--upto 4 --raw-keys --ignore-opcode 0x8a`): the step-1 opcode diff stays the single extra `Stop` at index 28 (nsr 54 against ruffle 52), and `_root.instance3.a` still answers 185@depth-5 against the reference's 131@depth-15 — the bind traces show BOTH engines carry multiple `a`-named placements in container 234 (ours 189@45 and 130@8, the reference's 131@15), so the `.a` key is a surface collision whose winner differs, and the holo placement decode itself (NSR id 189 depth 45 against the reference's id 131 depth 15) is the open forward rung behind the extra `Stop`. Container CTest 4/4 green, 1,831 assertions over 359 fixtures. Evidence in `debug-tmp/leo56/duel-d27.probe.txt`, `nsr-d27.worker.log`, `ruffle-d27.worker.log`, `nsr-d28dump.probe.txt`, `ruffle-d29dump.probe.txt`.
- 2026-11-24 (strata-box container): both debug surfaces were WIDENED and ALIGNED rather than narrowed. Every placed instance now answers a per-instance key whose path segment carries the placement depth — `name#depth` for a named placement, `@depth` for a nameless one — so sibling placements authored with the same name (leo56's container 234 carries `a` at depths 5, 8 and 45) each answer their own scalars instead of colliding on one last-writer key. The collapsed path key stays, written only by the placement the AVM1 name lookup resolves to: `child_by_name`/`get_name` take the LOWEST-depth same-named child (`../RuffleTrace/core/src/container.rs:841-869`), and a nameless placement never overwrites its parent's key. NSR carries the widened path in `__timelineUniquePath` (set at the bind site and at the first-placement site in `src/avm_session.cpp`); the reference worker's `emit_clips` threads the same rule with a per-parent `seenNames` list over its depth-ordered render list, and
  `MAX_CLIP_SCALARS` doubled to 8192. Pinned by `avm1-duplicate-name-depth-keys-demo.swf` (`twin#1` 91, `twin#5` 92, collapsed `twin` 91, nameless shape `twin#1.@1` 1). Duel d34 step 1: `shared-keys` 195 → 742, nsr-only 928 → 381, ruffle-only 153 → 315, and `_root.instance3.a.*` is gone from the shared diff; the remaining shared diffs are per-instance x/y drift of 0.08–1.23 px on `instance3#1.@13/@14/@15/@16/@66`. The field SETS still differ (our side answers `name` and the playhead pair for nameless non-clip placements; the reference answers `width`/`height` for named clips such as `ausg#3`, `bl#67`, `display#83` that we do not) and that field-set alignment is the next rung, ahead of the holo placement decode behind the extra `Stop` at index 28. Container CTest 4/4 green, 1,834 assertions over 360 fixtures. Evidence in `debug-tmp/leo56/duel-d34.probe.txt`, `nsr-d34.worker.log`, `ruffle-d34.worker.log`.
- 2026-11-24 (strata-box container): the per-instance debug FIELD set now answers the reference worker's canon set rather than every property the AVM object carries. `AvmSession::debugScalarState` emits the eight transform/display fields for every placed instance, the playhead pair (`currentFrame`, `playing`) ONLY for movie clips (`movie->sprites` membership, matching the reference's `movie_clip.rs` playhead against the graphic variants that carry none), and never `name` — the widened key already carries the authored identity. Script `width`/`height` answer from the ACTIVE timeline frame bounds, the same `movie->characterBounds(characterId, currentFrame-1)` read the `_width` built-in uses, falling back to a cached property only when those bounds are empty. Pinned on `avm1-duplicate-name-depth-keys-demo.swf`: the nameless shape inside `twin#1` answers no playhead pair, no `name` key appears, and `twin#1.width`/`height` answer positive from frame bounds although no script ever read
  `_width`. Duel d35 step 1: `shared-keys` 742, nsr-only 381 → 170, ruffle-only 315, `shared-diff` 118 — the shared diff is now only per-instance x/y drift of 0.08–1.23 px on `instance3#1.@13/@14/@15/@16/@66`. The remaining gap is VALUE coverage, not field set: the reference answers `width`/`height` for `ausg#3`, `bl#67`, `buch#1`, `display#83`, `es#7`, `grr#97` where our sprite-bounds walk returns EMPTY at those instances' current frames. Container CTest 4/4 green, 1,835 assertions over 360 fixtures. Evidence in `debug-tmp/leo56/duel-d35.probe.txt`.
- 2026-11-26 (strata-box container): the malformed-input canon landed as the reference's decode_tags rule — a tag whose CONTENT fails to parse is logged and skipped, decoding continues with the next tag, and only a tag longer than the remaining slice stops the walk while keeping the decoded prefix (`../RuffleTrace/core/src/tag_utils.rs:74-90`); no End tag is required. `lib/flashlite/src/swf.cpp` tolerates truncated tag headers/extended lengths and drops the Missing SWF End tag failure; the FWS declared length is advisory (short files keep the bytes present, oversized declarations allocate nothing) while the 256 MiB bound stays on compressed expansion; zlib expansion keeps partial inflate output (LZMA stays strict, matching the reference's hard LZMA failure). `src/movie_tags.cpp` stops at an over-length tag instead of throwing, warns at the root when the End tag is absent, and drops over-deep sprites with their bounded-recursion warning instead of failing the load. The
  runtime_tests/format_tests pins flip to the reference results: 28 of the 32 negative fixtures now LOAD on both engines, `oversize.swf` and `truncated-zws.swf` still reject on both, and `cyclic-sprite.swf`/`avm1-branch-recovery-demo.swf` stay reference-crash cases NSR handles gracefully. Container CTest 4/4 green. Evidence in `debug-tmp/fixture-sweep/`, commit `2ac7c05`.
- 2026-11-26 (strata-box container): the header frame-rate unit landed as twips (/20) on both engines — the NSR parser (`lib/flashlite/src/swf.cpp`) and `--inspect` divide by 20 and `tests/make_fixtures.py` writes `30*20`, matching the reference worker's `frame_rate` read. The bit-field "LSB-first canon" hypothesis was TESTED AND REJECTED the same day: the reference reader's own test vector (`../RuffleTrace/swf/src/read.rs:2722-2734`, `0b01010101` reads `false,true,…`) proves SWF bit fields are big-endian bit order (first bit = high bit of the first byte), so `ub()`/`sb()` in `lib/flashlite/src/swf.cpp`, `src/reader.h`, `src/inspect.cpp`, `src/audio.cpp`, the generator's `Bits` class and the runtime_tests ADPCM `writeBits` stay MSB-first (comments now cite the test vector). The fixture assertion audit (`tests/fixture_tests.py --runner ruffle`) drives the reference worker with the duel runner's cadence (one `tick(0.034)` per frame plus one ruffle-only load prime, since the worker sits
  at frame 0 until its first tick while NSR warms frame 1 at load): 17 batch-1 fixtures, 12 pass on the reference as authored, 19 checks disagree and are the open divergences to fix in NSR — the seek/re-entry fixtures answer one frame behind (ancestor-seek-stop-reentry `seek` 1/stopped vs 4/playing, child-goto-frame 1/playing vs 2/stopped, seek-back-reentry `k.m` 1/playing vs 4/stopped, `c` 1 vs 2, seek-fresh-placement-entry-lose `k.m.c` 1 vs 2), placement-matrix-order answers the pre-Move 13.0 at its stage, removeobject2-subtree-lifetime still shows `b.c` at tick 2, placed-child-entry-defer keeps the fresh child unplaced at tick 2 with root 1/playing, and sibling-target-before-refresh answers `sibling.playing` false. Two committed fixtures the current generator no longer emits (`button2-filter-recovery-demo.swf`, `edit-text-password-demo.swf`) and the untracked `avm1-clip-stop-at-last-frame-demo.swf` leftover were removed. Container CTest 4/4 green over the regenerated corpus (385
  fixtures).
- 2026-11-26 (strata-box container): the frame-rate canon CORRECTED the bullet above — the reference reads the header frame rate as a fixed 8.8 number (`read_fixed8`, `../RuffleTrace/swf/src/read.rs:137`), and `docs/swf-spec-19.txt:6178-6181` says one byte is ignored (`0x0C00` -> 12 fps), so the divisor is 256, not 20: `lib/flashlite/src/swf.cpp` and `src/inspect.cpp` now divide by 256 and `tests/make_fixtures.py` writes `30 << 8`. The old `30*20` header made the reference run at 2.34 fps, which froze every sweep playhead (the worker's `tick` also truncated fractional seconds via `FloatDuration::from_secs`, so sub-second sweep ticks advanced nothing). Both are fixed: the instrumented worker now ticks `FloatDuration::from_millis(seconds * 1000.0)` (rebuilt with the pinned `debug-tmp/leo56/bin-toolchain-1.97` PATH per README_FOR_CLAUDE_CODE.md:176-179), and `tests/fixture_tests.py` drops the driver-side prime tick because the worker primes frame 1 before READY itself. With the corrected
  clock the batch-1 EXPECT table in `tests/emit_assertions.py` was rebased to the reference answers (ruffle audit 19 -> 0 failures): ancestor-seek `seek` 5, placed-child-entry-defer `seek` 6/playing and root 3, reentry-order `box.a` playing, placement-matrix-order answers the pre-Move 13.0 (the Move re-matrix does NOT land at that stage — the cf14 composition answer 159.3 is stale under the new clock), removeobject2 keeps `b.c` at tick 2, seek-back-reentry `c` 4, seek-fresh-placement-entry-lose `k.m.c` 3/playing (the deferred frame-1 entry that stopped `c` at 2 does NOT reproduce on the corrected clock). NSR now fails exactly 3 of the rebased checks (placement-matrix-order 159.3 vs 13.0, seek-fresh-placement-entry-lose `c` 2/stopped vs 3/playing); those are the next forward rungs. The debug-surface naming divergence (`k#1` vs `instance1#1`) from cf16 is GONE: with the corrected header both engines read the PlaceObject2 `HasName` (0x20) field and answer `k#1`/`m#1`/`c#1` (duel-cf19:
  shared-keys 91, rootF 3/3.0). Evidence: `debug-tmp/fixture-sweep/duel-cf19.probe.txt`, `debug-tmp/duel-audit/ruffle-truth.txt`. Container CTest 4/4 green. Follow-up the same day: `probe_runner.py` now writes `worker.json`'s `swf` from `--game` (the reference worker reads the movie from that file, and the stale path behind it produced the `instanceN` naming and frozen-`rootF` readings in cf16-cf20); with it, the deferred frame-1 entry queue is REMOVED — the reference runs a fresh re-placement's entry AT the placement (cf21 trace: `c`'s Stop precedes the DoAction's `SetTarget`) and the seek's Play advances `c` to 3/playing, so the cf13 rule was a 2.34 fps artifact; duel-cf21 is MATCH with shared-diff 0 and CTest 4/4 green. NSR's last batch-1 gap: placement-matrix-order 159.3 vs the reference's pre-Move 13.0.
- 2026-11-26 (strata-box container): the cf14 rung re-cut as gotoAndPlay (`avm1-placement-matrix-order-demo.swf` root DoAction `GotoFrame(1)` + short action 0x06 `Play`) so the frame-2 Move is observable instead of frozen behind a stopped stage. Two reference playhead rules landed: a navigation refresh re-binds the destination frame without advancing placed clips' playheads (`refreshBoundTimeline(..., advanceChildren=false)` at `rootNavigation`/`navigateToLabel`), and a one-frame placed clip stops at its only frame instead of looping (the reference's `determine_next_frame` returns `NextFrame::Same` when `frames_loaded() <= 1`, then stops the clip; cf14's `q` answers `playing=false`, pinned in `runtime_tests.cpp`). TRIED AND REVERTED: the Game-pause child-suppression broke the avm1-child-goto-frame pin — the reference's `clip_exec_list` runs every placed clip's `run_frame_avm1` regardless of the stage's stop flag (cf23 duel: child at frame 3 under a stopped rootF) — and the load-bind
  consume broke the sound-sprite-timeline pin (load placements DO advance on the first Player frame). CTest 4/4 green.
- 2026-11-26 (strata-box container): the fixture audit (`tests/fixture_tests.py --runner both`) is 17 fixtures x 2 engines with exactly 1 failure: placement-matrix-order nsr 159.3 against the reference's 13.0 at the 6-tick stage. On the gotoAndPlay re-cut the reference's container oscillates 1<->2 every duel tick with the Move landing on ODD steps (cf34: even steps ruffle m=1/13.0 against nsr m=2/159.3; odd steps state-MATCH), so NSR runs one advance too many at even steps — the goto's Player frame must advance placed children when the stage plays on, and the navigation refresh's `__timelineLastSessionTick` consumption is the wrong clock for that; the monotonic Player-frame child clock (`avm_session.h:52`, `simulationFrameSequence`) is the open candidate. Evidence `debug-tmp/fixture-sweep/duel-cf34.probe.txt`.
- 2026-11-26 (strata-box container): the monotonic Player-frame child clock LANDED. Both placed-clip advance blocks in `refreshBoundTimeline` (the dynamic-clone and the regular timeline visit) now compare a per-clip `__timelineLastFrameSequence` stamp against `AvmSession::simulationFrameSequence` (`avm_session.h:52`, bumped once per Player frame at `avm_session_playhead.cpp:479`) instead of the refresh's frame argument: `rootNavigation` rewrites the session `tick` to the goto destination (`session_avm1_actions.cpp:392-399`), so the old `__timelineLastSessionTick` clock was hijacked by every root goto and froze placed clips after one advance (cf34: nsr `m` stuck at 2 against the reference's 2,1,2,1 oscillation). The reference's `enter_frame` runs every placed clip's `run_frame` once per Player frame regardless of the stage's rewritten clock, and the navigation refresh neither advances nor consumes the sequence clock. The root's own explicit-frame advance keeps the session-tick clock (rootF stays
  2, matching the reference). Sweep green: `tests/fixture_tests.py --runner both` = 17 fixtures x 2 engines, 0 failures; CTest 4/4. The cf14 runtime pin rebased to the frame-1 identity phase (13.0 at six advances — the worker-prime-consistent phase; the Move-phase 159.3 composition stays pinned by the cf31 duel). OPEN: the runtime AvmSession's no-prime path keeps a second `m` instance (the refresh oscillates `root/1:97:1:m` while the root's child list answers the frozen one) — pre-existing, not exercised by the primed worker.
- 2026-11-26 (strata-box container): the fixture corpus minimum-version re-cut LANDED. `tests/make_fixtures.py`'s `swf()` default was the illegal catch-all version 13 (236 fixtures over-marked); it now computes the minimum SWF version per fixture at generation from the tags used (`TAG_MIN_VERSION`, the spec's "minimum file format version is SWF N" statements in `docs/swf-spec-19.txt` — PlaceObject2/RemoveObject2/FrameLabel/DefineSprite/DefineFont2/DefineButton2 are SWF 3, ScriptLimits/SetTabIndex SWF 7) merged with the AVM1 opcode `introducedVersion` floor from `schemas/avm1/swf*.json` (the walker recurses into DefineSprite bodies — id+count layout — and DoAction/DoInitAction action streams including function bodies), plus feature gates the tags alone miss: PlaceObject2 clip actions → 5, FrameLabel anchor byte → 6, CWS compression → 6. Explicit `version=` stays only where the fixture tests a version family (names carrying swfN, the pre-v6 FrameLabel pair, the raw-header
  oversize/resource-limit negatives, the UTF-8 string gate at 6). `tests/fixture_tests.py` gained `--maxVersion int` and orders the run by (header version, name). Header counts after the re-cut: v1 27, v2 2, v3 134, v4 32, v5 31, v6 60, v7 17, v8 29, v9 18, v10 4, v13 1. Sweep: 16 fixtures x 2 engines at `--maxVersion 3` and 17 x 2 full, 0 failures; CTest 4/4 after rebasing the square-C pin (13→6, the CWS gate) and the ImportAssets pin (6→5, the spec floor). OPEN: the runtime-vs-worker no-prime instance split noted in the clock bullet.
- 2026-11-26 (strata-box container): the AVM1 branch-domain canon landed on the ActionJump/ActionIf (0x99/0x9D) classifier in `src/movie_avm1_lower.cpp`: a target at or past the action block end stays `VmBranchTarget::End` — the reference reads past the end as an implicit return (`../RuffleTrace/core/src/avm1/activation.rs:545`), and the nested block-end fixture (`nested-frame-branch-end-demo.swf`, jump +1000) keeps its defined behavior — while a target before the block start is the new `VmBranchTarget::BeforeStart`: the reference's `reader.seek` underflows and panics there, so `src/movie_tags.cpp` refuses the whole movie with the reason "Branch before the action block start: the movie was refused". The refusal is collected during the tag walk and raised AFTER it, so the per-tag catch-all cannot downgrade it to a warning; `avm1-branch-recovery-demo.swf` (jump -6) now refuses on both engines and the launcher pops the reason up (`!playable` popup in `src/main.cpp` beside the existing
  `guard()` throw popup). The fixture sweep's `expectedRejected` list gained the fixture. The same-day ASan pass over the runtime suite found two latent `NativeCompiler` defects, both fixed: `invokeValue` sized the padded numeric buffer by the declared parameter count, so a variadic call overran it (`std::max(params, args)` now), and `Avm2Interpreter`'s `const Abc &abc` member bound into `compile()`'s temporary batch (`compile({abc})`), so the fallback runtimes now reference a `std::deque<Abc>` owned by the impl. Parity probe (`debug-tmp/leo56/load_parity.py`, survival metric): SWFv5 55 fixtures 0 disagreements; full corpus 358 fixtures, 1 disagreement — `cyclic-sprite.swf`, where the reference stack-overflows and NSR pauses with "Cyclic or excessively sprite graph" instead (safer, pinned `!playable`). Container CTest 4/4 green.
- 2026-11-27 (strata-box container): the fresh-replacement entry restart landed in `src/avm_session.cpp`'s placement visit: the fresh-instantiation branch (`!wasPlaced`) now resets the playhead — `__timelinePlayheadStarted=false`, `currentFrame=1`, `playing=true`, `__timelineLastSoundFrame=-1` — so a loop's re-placement after an unplace is a NEW object at frame 1 that re-runs its frame-1 entry (cf17 `avm1-fresh-replacement-entry-restart-demo.swf`, SWFv3: the re-placed `c` sits stopped at 1 on every loop pass; NSR had resumed the reused object at the old seek frame 3, playing, with no Stop). A seek in the SAME refresh still overwrites the fresh playhead below (cf10's `m/c` goto parks `c` at its frame-3 entry), so the `__timelineExplicitFrame` clear at this site was TRIED AND REVERTED — it regressed cf10's same-frame seek of a freshly placed grandchild. The drain leg (cf16 `avm1-seek-replacement-after-remove-entry-demo.swf`) pins the seek re-placement of a removed grandchild: its seeked
  entry lands at the seek (`c` stopped at 2 after the frame-2 RemoveObject2 and the frame-3 `k`→1 / `k/c`→2 seek). Fixture malformedness fixed on the way: a DefineSprite's declared frame count must equal its ShowFrame count (cf16's 3-vs-2 `c` sprite froze the NSR root via the clamp; cf17's `k` sprite lacked its terminating tag(0) → "Missing nested End tag" froze the root too). Sweep 19 x 2, 0 failures; runtime 1,899 assertions 0 failures; CTest 4/4; leo56 step-1 duel d75 opcodes aligned 53/53, opcode-first-diff none (shared-diff 90→88, the two closed pairs are float noise). Evidence `debug-tmp/leo56/nsr-pin16c.probe.txt`, `ruffle-pin16cr.probe.txt`, `nsr-pin17c.probe.txt`, `ruffle-pin17cr.probe.txt`, `duel-d75.probe.txt`. The depth-71 `instance17` vs `instance16` shift was INVESTIGATED the same day (duel d76 with a temporary `session.naming` trace at both handle sites, since removed): NSR's naming sites match the reference's `post_instantiation` canon (clips AND buttons, named
  placements skipped), and the shift is a PLAYHEAD-PHASE symptom — NSR's container 234 advanced to its frame 143 where the depth-71 button 195 binds (its birth 142) and takes the next counter slot, while the reference's 234 playhead never placed 195 on this route (no `Place(195)` anywhere in `ruffle-d76`); the reference's `instance16` is 190 placed at 234 frame 111 after the frame-111 `remove_depth=71` dropped the old `instance4` (id 61). The open rung is therefore 234's advance phase, not the numbering rule. The bare-Stop frame-action shape was pinned as canon the same day (cf18 `avm1-stop-ends-frame-action-demo.swf`, SWFv3): a clip's own frame action opening with Stop (0x07) freezes the CLIP at that frame — the reference's step-1 stream shows `Stop base=_level0.instance3 target_frame=Some(111)` and 234 never advanced past 111 — while the root keeps advancing and looping; a trailing Play in the same stream resumes the clip (tested, both engines agree), so the freeze pins the bare
  Stop. NSR already matches this shape (k frozen at 3, root loops; two `runtime_tests.cpp` checks); the earlier NSR root-freeze in the probe was a fixture artifact (a 6-declared/5-Shown root). Sweep 20 x 2, 0 failures; runtime 1,901 assertions.
- 2026-11-27 (strata-box container): the fresh-instantiation frame-1 subtree numbering canon was pinned as a fixture (cf19 `avm1-fresh-instantiation-subtree-numbering-demo.swf`, SWFv3): a container placed at root frame 3 whose frame 1 places sprite 93 and whose frame 4 places sprite 94 must number the frame-1 sprite FIRST in add order (`instance2` before `instance3`) — the reference's `post_instantiation` adds a clip's FRAME-1 children during its instantiation, depth-first add order, which is what leo56's depth-71 numbering shift reads off (the reference numbered the container's frame-1 button 61 `instance4` at the instantiation; a walk landing on the parent's tick numbered the frame-142 button 195 first and pushed 61 to `instance16`). Both engines already agree on this shape, so cf19 is a canon pin, NOT an engine fix; the engine-side reproduction of the re-instantiation walk divergence stays OPEN (the fixture's top-level walk numbering did not manifest the shift; the re-instantiation
  + large-parent-tick shape with the reference's fresh-name-per-instantiation semantics complicates a fixture). Runtime pin phases: the runtime AvmSession steps TWO Player frames per 0.034s advance, so ONE advance lands on the container's frame-1 entry (root frame 3, container frame 1, s1 on the playhead, s2 unnumbered) and +4 more lands on the late sprite at container frame 4. Sweep 21 x 2, 0 failures; runtime 1,905 assertions 0 failures; CTest 4/4. Evidence `debug-tmp/leo56/dump_cf19_keys.py`, `dump_cf19_nsr.py`.
- 2026-11-27 (strata-box container): the clip-bounds twip-grid quantization landed in `src/movie.cpp`'s `characterBounds` union: the reference's `node.bounds(BoundsMode::Script)` maps each child corner through its placement matrix in INTEGER Twips before uniting, so a 40 px box placed with a=d=57044/65536 answers 34.8 px (696 twips), not the float accumulation's 34.81689453125. cf20 `avm1-bounds-union-twip-quantization-demo.swf` (SWFv3) pins the pair on both engines (verified on the reference first: `instance1#1.width/height` 34.8). Duel d77 (`--upto 1 --raw-keys --ignore-opcode 0x8a --keep-going`): shared-diff 90 → 82 — the `a.width` 57.92687606811524-vs-57.95 pair closed; the `_root.height` 789.05-vs-789.1 pair (one twip at the stage union) and the x/y representation noise (316.84999999999997 vs 316.85) stay open. Sweep 22 x 2, 0 failures; runtime 1,908 assertions 0 failures; CTest 4/4. Evidence `debug-tmp/leo56/duel-d77.probe.txt`.
- 2026-11-27 (strata-box container): the debug position pair landed on the integer-Twips grid: the reference's display-object transform stores positions in INTEGER Twips, so NSR snaps the debug-surface `x`/`y` emission to the grid (`src/avm_session.cpp` `debugScalarState` instance-scalar insert; `src/avm_session_helpers.h` `initializeTimelineProperties` keeps the bind-time write on the same grid). A scaled-under-translated chain of three placements each at a=d=57044/65536 tx 260 twips answers 260 → 486 → 683 twips (13 / 24.3 / 34.15 px), not the float chain's 34.164647216796875. cf21 `avm1-debug-position-twip-grid-demo.swf` (SWFv3) + `runtime_tests.cpp` pin the chain on both engines (verified on the reference first: deepest `instance3#1.x/y` 34.15, `debug-tmp/leo56/cf21-ruffle.txt`). Duel d79 (`--upto 1 --raw-keys --ignore-opcode 0x8a --keep-going`): shared-diff 82 → 27 — the x/y representation-noise family (`bl.x` 316.84999999999997 vs 316.85, `@13.x` 146.95000000000002 vs 146.95) closed; the
  `_root.height` 789.05-vs-789.1 stage-union pair and the `a#45` subtree scale family (NSR's extra 76417/65536 factor on `instance3#1.a#45.@1/@2/@3/@15` scaleX/scaleY) stay open. Sweep 23 x 2, 0 failures; runtime 1,911 assertions 0 failures; CTest 4/4. Evidence `debug-tmp/leo56/duel-d79.probe.txt`.
- 2026-11-27 (strata-box container): the debug scale triple landed as the node's LOCAL placement decomposition: the reference's debug worker decomposes the node's own matrix for `scaleX/scaleY/rotation` while `x/y` stay global, so a chain of distinct per-level scales answers each level's own placement scale, not the accumulated product. NSR keeps an authored `__timelineLocalScaleX/Y/Rotation` triple beside the world pair (set at the refresh's placement visit from the placement matrix, or the script override already converted to local) and `debugScalarState` emits it for the triple (the instance dump cap went 64 → 256 so the internal keys survive). cf22 `avm1-debug-placement-local-scale-demo.swf` (SWFv3) + `runtime_tests.cpp` pin 0.87042236328125 / 0.5 / 0.70001220703125 on both engines (verified on the reference first, `debug-tmp/leo56/cf22-ruffle.txt`). Duel d80 (`--upto 1 --raw-keys --ignore-opcode 0x8a --keep-going`): shared-diff 27 → 13 — the whole `a#45` scale family closed; left
  are the bounds twip pairs (`_root.height` 789.05 vs 789.1, `instance3#1.width` 1276.6 vs 1276.55) and last-digit float noise on the local rotation/scale decomposition (`zahn#28.@2/@5/@7/@14` rotation, `@15` scale, `a#45.@15` rotation). Sweep 24 x 2, 0 failures; runtime 1,914 assertions 0 failures; CTest 4/4. Evidence `debug-tmp/leo56/duel-d80.probe.txt`.
- 2026-11-27 (strata-box container): the bounds corner mapping now matches the reference's render-matrix rule exactly: `bounds_with_transform` recurses with the composed matrix and maps each corner through `ruffle_render::matrix::Matrix`, which rounds the COMBINED f32 product to Twips with IEEE ties-to-even (`round_to_i32`, Flash's own rounding) before adding the Twips translation. NSR's `characterBounds` union and the stage union now use f32 coefficients (raw/65536) with `std::nearbyint` (ties-to-even). The per-product `Fixed16::mul_int` floor (the SWF matrix crate's rule, NOT the bounds path) was TRIED AND REJECTED the same day: duel d81 shared-diff 13 → 17, it broke the `a.width`/`a#45.width` 57.95 pairs; the ties-even form restores them (d82 shared-diff 13). The bounds residue left (`_root.height`/`instance3#1.height` 789.05 vs 789.1, `instance3#1.width` 1276.6 vs 1276.55) is the per-level COMPOSITION rounding: the reference maps each leaf through the composed matrix whose
  translation is Twips-rounded at every level, while NSR unions the clip's local bounds first. Sweep 24 x 2, 0 failures; runtime 1,914 assertions 0 failures; CTest 4/4. Evidence `debug-tmp/leo56/duel-d81.probe.txt`, `duel-d82.probe.txt`.
- Full archive scan with 12 jobs and a five-second per-file limit inspected 4,589 SWFs. It reported 3,295 parsable (2,137 interactive, 9 timeline-only, 1,149 unsupported), 37 rejected, 30 processes terminated by SIGSEGV and 1,227 timeouts. These are startup classifications. Timeout counts depend on load. Local TSV is `debug-tmp/audit-73e1126.tsv`.
- To repeat the level comparison, run each build with `--debug-frames 1 tests/fixtures/level-stack-root-demo.swf OUTPUT.png`. Open the same fixture with file access in Ruffle desktop and compare the square inside the stage. Ruffle's exporter uses the default null navigator in this checkout and renders only the host red square, making it unsuitable for this external-file check.
- Local evidence includes `debug-tmp/audit-level-*.png`, `audit-leo-current/`, `audit-leo-baseline/`, `audit-leo-ruffle/`, `audit-rabbit-current/` and `audit-rabbit-baseline/`. The Ruffle checkout is based on upstream `6cc7a26a`, with local tracing commits through `50991428` and uncommitted debug-worker instrumentation. The stdin worker uses native 650×550 input coordinates and reports metadata. Its images were captured separately on a private headless compositor. [Ruffle usage documentation](https://github.com/ruffle-rs/ruffle/wiki/Using-Ruffle)
- 2026-11-28 (strata-box container): the Button2-navigation contradiction closed on authored removal, not on action source. A plain button seek into a frame containing `rope` still runs NO descendant frame-1 entry (nav-manager fixture, d129-d131), but a child taken off the display list by `RemoveObject2` and then re-placed by the seek is a NEW instantiation: the reference runs its frame-1 `Stop` at the end of the button action sequence. `avm1-button-seek-removed-child-entry-demo.swf` (SWFv3, generated and verified on the reference first in d137/d138) has root place `box` (sprite 96) with a `t` (sprite 97) whose frame-1 Stops it, `box` frame 2 remove the depth, and a button `SetTarget /box` + `GotoFrame 0`; the reference's opcode stream ends with `Stop` on the re-placed `_level0.box.t`. LANDED in `src/avm_session.cpp`: `unplaceRemovedTimelineSubtree` stamps `__timelineRemovedByTag` at the three tag-driven unplace sites, the placement visit reads and clears it, and the seeked-placement
  descendant-entry gate admits `avm1ActionExecutionDepth > 0` when either `avm1TimelineScriptSource` or that stamp is true. The deferred-root patch in `src/session_avm1_actions.cpp` was tested alone (d141) and REVERTED; it does not fix the discriminator. Isolation: HEAD runtime check fails (d139), `avm_session.cpp`-only passes (d140), both patches pass (d138), final `avm_session.cpp`-only passes with the new runtime assertion. d143 focused hub dump: `bl#67.t#2.playing` false/`0.0` at all four dump points with the key absent from every `shared-state-diff`; d142 recorded full route and d145 label-free raw-coordinate rerun keep opcode parity and no `t.playing` split (standing 14/24-key bounds/float residue only). d146 re-ran the raw post-hub route with a shot after every step: headless frame transitions align on both engines at posthub-02→03, 03→04, 04→05 and 06→07 (NSR alone has two late 2,197-pixel UI twitches at 13→14→15), so the generator image does not appear early in the probe; this is
  diagnostic, not live proof. CTest 4/4, runtime 1,926 assertions over 404 generated fixtures. Route note: labels in `leo56-route.draft.txt` are descriptive and may be wrong (user correction); the JSON coordinates are authoritative, and the generator image is at the EXIT TO APARTMENT. Probe screenshots remain diagnostic, not live proof; same-state rendered comparisons need `-fuzz`.
- 2026-11-28 (rocket-button opcode hunt): the seeked-placement gate was widened from "the visited frame carried an authored removal" to "the placement's own depth was last cleared by an authored removal before this birth". `avm1-button-seek-move-replacement-entry-demo.swf` (SWFv3) is the generated discriminator: `box` places `t` (sprite 100), its frame 2 `RemoveObject2` clears depth 1, frame 3 places a NEW `t` (sprite 98) whose frame-1 action Stops it, and a button seeks `/box` straight to frame 3. Verified on the reference FIRST with `debug-tmp/fixture-sweep/ruffle-moveref-ruffle-validate.probe.txt`: after the click `box.currentFrame=4`, `box.t.characterId=98`, `box.t.currentFrame=1`, `box.t.playing=0`, and the trace ends with the fresh clip's `Stop`; before the NSR fix `t.playing=1` and it advanced to frame 2. LANDED: `timelineDepthRemovedBeforePlacement` in `src/avm_session.cpp` walks backward from the placement birth and stops at the depth's previous placement, so only a true
  last-event `RemoveObject`/`RemoveObject2` opens the entry. The generic `PlaceObject` replacement in `avm1-navigation-room-manager-demo` (`rope`) still queues nothing. The full `d224btn3center` route from frame 0 now has exactly aligned opcode streams at steps 303, 306 and 312, and the `fahrkarte#105.playing/currentFrame` split is gone; step 362 still has `opcode-first-diff=9` and remains the next hunt. The load-order pin `avm1-initial-frame-entry-order-demo.swf` (x=12 from parent append 1 then child append 2) was likewise verified on Ruffle first (`ruffle-initialentry-ruffle1`) and then NSR. Runtime 1,970 assertions over 420 generated fixtures, CTest 4/4.
- 2026-11-28 (fixture harness): `tests/fixture_tests.py` could hang on the reference worker because it asked for metadata-only frames while the worker always negotiated png-binary and streamed a warmed frame into stdout; the unread bytes blocked the following debug-state reply. The harness now asks for png-binary, consumes the `frame` JSON plus the `@FRAME` length exactly, and reads the `bye` reply before waiting. `avm1-initial-frame-entry-order-demo.swf` then passed Ruffle 1/1 and NSR 1/1, and the full Ruffle-first sweep passed 27/27 with 0 failures before the NSR sweep also passed 27/27 with 0 failures. This was a harness fix, not an engine semantic change.
- 2026-11-28 (strata-box container): the raw-record duel exposed a worker INPUT-PRECISION bug, not a timeline rule. `debug-tmp/leo56/live_replay_duel.py` replays the unabridged `leo56-record.jsonl` at its recorded 10 FPS cadence; d147's first divergence was the frame-1092 click `(249.01171875, 223.8984375)`, where NSR's worker truncated both coordinates to zero and the reference hit authored button asset 190. d148's full-scalar dumps at frames 1085/1090/1091/1092/1093/1095/1125/1160 isolate the split to that click. LANDED: `InputEvent` stores double movie-space coordinates, `worker.cpp`, `AvmSession::loadInputReplay`, `AvmSession::restore`, and the desktop `framePoint` handoff keep them fractional. Generated-fixture-style pins: `tests/runtime_tests.cpp` asserts fractional save-state/replay values and a fractional `buttonAtPoint` hit, and `tests/worker_protocol.sh` drives both worker entry paths with `(12.5, 7.25)` and checks the `NSR_TRACE_INPUT` log. d150's raw replay through frame 1210 has
  opcode parity and no character/playhead split; the residual state diff is the standing 14-key bounds/float family plus the known debug-surface instance-number shift. CTest 4/4; runtime 1,928 assertions. Evidence: `debug-tmp/leo56/duel-d147.probe.txt`, `state-d148.json`, `duel-d150.probe.txt`, `d150-stdout.txt`.
- 2026-11-28 (strata-box container): the debug bounds pair now walks the LIVE child display list instead of a sprite's authored frames. The reference's `bounds_with_transform` (`../RuffleTrace/core/src/display_object.rs:1422`) starts from an empty MovieClip self box (`movie_clip.rs:2680`) and unions each child's bounds through its own matrix, while `bounds()` uses an identity chain (`:1377`) and `_width`/`_height` use `local_bounds()` with the node's own matrix (`:1383`). NSR's `refreshBoundTimeline` had folded `characterBounds(spriteId, currentFrame-1)` into both folds, so a stopped container reported stale art after its child advanced. LANDED: the bounds walk skips a sprite character's static box and descends into its placed children; `stampInstanceBounds` keeps two accumulators — the script pair starts at `localMatrix(child)`, the debug pair at identity — and `debugScalarState` prefers the live debug pair. cf27 `avm1-live-child-bounds-demo.swf` (SWFv3) verifies this on both engines
  first: the container stops at frame 1, its child advances to frame 2 where a Move restores full scale, and the container answers 40/40 px (HEAD answered 20/20). Runtime 1,931 assertions, CTest 4/4; d152 raw replay keeps opcode parity through frame 1210 (`debug-tmp/leo56/duel-d152.probe.txt`), leaving the mixed float/bounds residue for the next rung.
- 2026-11-28 (strata-box container): the worker's immediate-input path now exposes the same live button-state bounds the reference reports. Before the fix, `debug-tmp/fixture-sweep/duel-cf37f.probe.txt` showed NSR 0 px against the reference's 80 px on hover while the root was still stopped; after `advance(0.)` binds the display state without frame scripts or child advancement, `debug-tmp/fixture-sweep/duel-cf37i.probe.txt` is MATCH at every idle/hover/leave/click step with `shared-diff=0`. The generated `avm1-button-live-child-bounds-demo.swf` (SWFv3) has only Over|Down (scaled shape 96) and Hit (shape 1) records, so it separates visual-state bounds from hit bounds rather than pinning one game. `debug-tmp/leo56/duel-cf37replay.probe.txt` keeps opcode parity through raw replay frame 1600; the 10-key bounds/float residue and the depth-71/79 instance-number shift remain separate legs. Runtime 1,935 assertions, CTest 4/4.
- 2026-11-28 (goto-queue order): root frame actions, ancestor-seeked child entries and script-authored self-gotos now share one `DeferredFrameScript` FIFO (`src/avm_session.h`, `src/session_avm1_actions.cpp`, `src/avm_session.cpp`) drained at the end of the seeking action-record sequence in goto call order. The previous two-queue drain ran the root's frame-112 Leo animation before `bl`'s frame-1 stops on leo56's exit click; with the shared FIFO, d162's step-105 opcode streams align. `avm1-button-child-root-entry-order-demo.swf` pins child-then-root goto order (`x=2, y=0`, duel `order3`), and `avm1-button-self-goto-entry-defer-demo.swf` pins a button inside a sprite seeking its own timeline (`_root.y=2`, duel `selfgoto`; reference stream `GotoFrame, Play, Stop` then the frame-2 entry). Runtime 1,936 assertions, CTest 4/4.
- 2026-11-28 (frame-entry order): regular player-frame entries now follow the reference's global execution list. `refreshBoundTimeline` collects entries during the bind and drains them once after bind in descending `__avm1ClipExecutionSequence`; a child that is newly placed or whose playhead starts on this Player frame is grouped with its placing/parent clip instead of its old placement birth. Every sibling `DoAction` tag on one frame shares the queue until all tags have run, and a goto past the last authored frame parks the playhead without running that frame's script. `RuffleTrace/core/src/avm1/runtime.rs:501` captures the next clip before running the current one and `add_to_exec_list` prepends new instances; `ActionQueue::DEFAULT_CAPACITY=32` is only a `VecDeque` hint, while `ScriptLimits.MaxRecursionDepth` defaults to 256 (`docs/swf-spec-19.txt:1526-1536`). Generated pins cover x=123 (`avm1-frame-script-queue-order-demo.swf`, `avm1-child-goto-destination-entry-order-demo.swf`),
  x=398 (both sibling-DoAction variants), x=13/frame 2 (`avm1-child-goto-past-last-frame-demo.swf`), and x=21 (`avm1-existing-sibling-frame-script-order-demo.swf`, `avm1-fresh-playhead-entry-order-demo.swf`). The fresh-playhead shape was verified on the reference before NSR; duel `step207fresh` reports `opcode-first-diff=-` at steps 72/83/193/199 and the final compare, with 0.05/precision bounds and observer-surface instance-name residue only. Generator 417 fixtures, runtime 1,965 assertions, CTest 4/4. New leo56 duels now write under `debug-tmp/leo56/runs/<tag>/`; old top-level run artifacts were archived under `archive/2026-11-28-frame-order-fixes/` or deleted. The d208settled full settled-route re-run (272 steps from frame 0) is opcode-clean after step 1; the step-1 split is a single reference `StopSounds` trace record, and the remaining state residue is 0.05/precision bounds plus the observer-surface `instance66#1` vs `instance127#1` fahrkarte child-name split. Image metrics stayed
  unchanged at 5% fuzz (rocket-final AE 42,419, rocket-pult AE 43,404, leo-before-exit AE 69,418).
- Git records 256 changed files between `c25ae6a` and `1cd521f`. The stash was empty and the unreachable commits found by Git predate that batch. Individual edits within the batch have no attributable commit in this checkout. Conclusions above identify source-confirmed differences, reference comparisons and remaining game observations at their respective levels of evidence.
- 2026-11-28 (nested fresh frame entry order): the final rocket-button opcode split (step 362 of the winning leo56 route) was an execution-list slot inheritance gap, not another seek-gate rule. In the reference, an existing clip's regular frame places a fresh child whose first frame places a grandchild; the recursive bind queues the placing parent's entry before descending, so all three entries share the parent's slot. NSR ranked the grandchild by its own newer `__avm1ClipExecutionSequence`, draining its Stop before the existing `b` frame-730 script. `AvmSession::refreshBoundTimeline` now looks up the placing parent in `regularFrameEntries` and reuses that collected sequence, falling back to the parent's own sequence only when no entry was collected for it. Generated pin `avm1-existing-parent-fresh-nested-entry-order-demo.swf` (SWFv3: parent append 1, fresh child append 2, grandchild append 3) was verified on the reference FIRST (`x=123`, parent at frame 2 stopped, child/grandchild at
  frame 1 stopped) and failed on NSR at `x=312` before the fix; it now passes on both. The full frame-0 `d225nested` duel has 20/20 opcodes at step 362 and `opcode-first-diff=-` at every step, with only the standing precision bounds and observer-surface instance-number residue. Runtime 1,973 assertions, CTest 4/4, `tests/fixture_tests.py --runner both` 28 fixtures x 2 engines with 0 failures, and a full generated-corpus load-parity pass over all 384 emitted SWFs on both workers (`debug-tmp/fixture-sweep/corpus-parity-after-simplify.txt`): only `cyclic-sprite.swf` disagrees, the previously documented case where the reference stack-overflows and NSR safely refuses. The winning route is preserved as `debug-tmp/routes/leo56_full_route.txt` for future route work.
- 2026-11-28 (strata-box container): AVM1 string opcodes now use version-gated ToString coercion. Three generated fixtures (`avm1-string-coercion-swf4/5/7-demo.swf`) were verified on Ruffle FIRST and then reproduced as NSR failures: NSR answered `undefined` as `"undefined"` in SWF 4/5, so `StringEquals ""` was false, `StringLength` was 9, and `StringAdd("x")` had length 10. `src/avm1_vm_ops.h` gained `legacyString(value, swfVersion)`: Undefined becomes `""` before SWF 7 and Boolean becomes `"1"`/`"0"` before SWF 5; it is applied at every AVM1 string-coercion site (StringEquals, StringLength, StringAdd, StringLess, StringGreater, StringExtract, ToString, Add2, and variable/member names), while versionless synthetic records keep typed behavior. SWF 4 fixture targets use `/` for root because `/_root` does not resolve there; SWF 5+ use `/_root`. Expected display-property results are SWF 4 `1/0/1/1`, SWF 5 `1/0/4/1`, SWF 7 `0/9/4/10` for x/y/rotation/scaleX. This closes the generic rule
  behind I-Pong's SWF 4 `/highscores` frame-1 `recordcount ne ""` guard; no title-specific branch was added. Two stale ignored artifacts not emitted by `tests/make_fixtures.py` (`avm1-live-bounds-corner-rounding-demo`, `avm1-replace-keeps-matrix-demo`) were copied to ignored `debug-tmp/stale-fixtures/` and removed from `tests/fixtures/` so the assertion sweep reflects current generators. Sweep 33 fixtures x 2 engines, 0 failures; runtime 1,986 assertions 0 failures; CTest 4/4. I-Pong's Start click is settled at `(328,276)` inside character 72's authored HitTest union `(277.6,266.2)..(389.71,286.45)` px; route `debug-tmp/routes/ipong-play-track` tracks live `BallX` and scores.
- 2026-11-28 (strata-box container): post-fix full frame-0 NSR replay is green: `debug-tmp/ipong/final-nsr/nsr-final.probe.txt` settles at root frame 148, presses `(328,276)`, follows `BallX` at y=388 for 90 ticks, ends at root frame 188 with `Score=64` and `Lifes=3`, and writes a final screenshot. `debug-tmp/ipong/highscore-check/nsr-hsfinal.probe.txt` confirms root frame 31's `tellTarget("/highscores") stop()` lands with `/highscores` at frame 1 and `playing=false`. At matched root frame 44 the reference and NSR now agree on the stopped high-score clip; the full paired duel (`debug-tmp/routes/ipong-duel-track`, `debug-tmp/ipong/duel-final/`) still cannot pass because the reference worker parks its root at frame 44 while its `advanced` replies say `paused=false`, `frames_loaded=1121`, and `_root.playing=1`. Switching the worker to `LoadBehavior::Blocking` and adding temporary frame-count scalars did not change the park, so those worker edits were reverted; the paired-route limitation
  is harness-side and no title-specific NSR change was made for it.
- 2026-11-28 (GUI frame delivery): the reported I-Pong freeze with audible game audio was a worker-protocol scheduling stall, not an AVM1 playhead stop. `debug-tmp/input-trace.log` from the failing run shows `worker.protocol advanced … renderPending=1` repeating after tick 164 while no `send render` line followed; the last `worker.frames present` was tick 162. Under backpressure each GUI callback accumulated more than one movie frame of wall time, so the old tick-first `WorkerClient::dispatchIfIdle` sent another catch-up tick forever and never presented the frame it already owed. `src/worker_client.h` now exposes `workerNextDispatch`: a render owed by a completed tick outranks a due tick, while an input-only render request stays behind due simulation so continuous mouse motion cannot starve ticks. Runtime pins cover both priorities and the in-flight gates. Opt-in `worker.protocol` / `worker.frames` trace scopes were added to separate this path from worker playhead logs. Container CTest
  4/4, runtime 1,987 assertions.
- 2026-11-28 (worker frame transport): after the freeze fix the user reported missing frames and slow playback in both traced and no-logging GUI runs. `debug-tmp/ipong/gui-input/render-cost.txt` and `render-phases.worker.log` separated the costs: ticks were ~2.6–3 ms before gameplay but ~56 ms during it, while each `render` spent ~61–66 ms and `session.profile` showed rasterization itself was often microseconds. PNG encoding/writing dominated. `src/worker_frame.h` now defines a negotiated `raw-rgba8888` frame format; `ready` advertises `frameFormats`, `negotiate` selects either format, and each `frame` reply declares `format`, `width`, and `height`. The GUI selects raw frames when advertised and retains an automatic PNG fallback; probes and legacy clients keep `png-binary`. Runtime pins cover raw byte count, encode/decode, and format-name parsing, and `tests/worker_protocol.sh` validates `@FRAME` payload lengths for both formats. A 640×400 I-Pong probe
  (`debug-tmp/ipong/gui-input/raw-cost2.worker.log`) now measures ~15–17 ms per render. Container CTest 4/4, runtime 1,989 assertions.
- 2026-11-28 (equivalent-frame bind reuse): `debug-tmp/ipong/gui-input/raw-cost2.worker.log` still showed ~43–51 ms gameplay ticks even after raw transport; `nav-profile2.worker.log` narrowed that to 27 repeated sprite-98 gotos from authored frame 3 to frame 2, whose placements are identical. Ruffle's `run_goto` aggregates placement deltas and runs the destination frame without re-instantiating unchanged children, so `src/movie.h` now provides `timelineFramesBindEquivalent` and `AvmSession::timelineGotoBindEquivalent` gates a generic root/child seek reuse: the playhead still moves, the destination DoAction still queues/runs, and the display-list bind is skipped only when active placements, removal history, and dynamic-text bindings all match. `avm1-equivalent-frame-goto-demo.swf` was checked on the reference first (x=1232, y=1, parent frame 2 stopped, child frame 1 stopped), and the runtime pin additionally asserts a nonzero skip count. The intentional `NSR_DISABLE_TIMELINE_BIND_SKIP` A/B
  path passes the same fixture with full rebinding. I-Pong's `nsr-bind-on.worker.log` now reports ~8 ms gameplay ticks against ~43 ms in `nsr-bind-off.worker.log`, with 756 traced sprite-98 skips over a 40-tick replay. Container CTest 4/4, runtime 1,992 assertions, fixture sweep 34 fixtures x 2 engines.
- 2026-11-28 (shared debug clocks): frame-label lookup and input replay now use the same one-based/monotonic clocks as the reference. On Ruffle, `frame-label-demo.swf` resolves `intro`→1 and `play`→2 through `frame_label_to_number`; NSR's `Movie::frameForLabel` was the only zero-based public accessor, so it now returns the one-based frame number while `frameIndexForLabel` carries the internal zero-based index for `gotoLabel`, root/level/child navigation, and nested AVM1 scripts. Worker `goto` replies from both engines now carry the shared 1-based `frame` field (I-Pong `Start game`→149). The reference input log records `player.frames_advanced_total`; NSR's recorder had used the root playhead `tick`, which collapses or shifts when the root stops or loops, so `appendInputRecord` and `drainReplayQueue` now use `AvmSession::simulationFrameSequence`. Runtime pins cover the one-based lookup, zero-based navigation, recorded frame 7, and replay frame 2/3 boundary. Container CTest 4/4, runtime
  1,995 assertions, fixture sweep 34 fixtures x 2 engines, 0 failures.
- 2026-11-29 (strata-box container): an authored AVM1 `Stop` resumes generically by rewinding the root's explicit-frame refresh origin, not by jumping the playhead. While the root is parked, placed clips keep advancing `avm1Clock` and restamp `__timelineLastSessionTick`; on a child's `../` + `Play`, `AvmSession::resumeFromAuthoredStop()` now resets that stamp to the parked `tick` so frames behind the stopped refresh are no longer ignored.
  The candidate that moved `tick` to `avm1Clock` matched MRS's root but fast-forwarded frame scripts and left `Tableau#1.currentFrame=89` against Ruffle's 71, so it was rejected. Ruffle-first SWFv3 fixture `avm1-nested-button-parent-play-demo.swf` models the stopped root, nested button `Play` and frame-16 parent resume; its runtime pin fails on the stale stamp and passes on the reset. Both AVM1 `Play` paths (record execution and dispatch) call the shared helper.
  Shared probe duel evidence: `debug-tmp/routes/mrs-menu-newgame-probe.txt` enters the game and `mrs-paper-click-probe.txt` hovers `(250,150)`, ticks once, then clicks; `duel-paperfix2.probe.txt` matches Ruffle at root 300/301/321/421/521/621/721/759, paper removal, and `Tableau` 71, while `duel-noclickduel1.probe.txt` parks both at root 300/paper 8.
  The old `resolved=undefined` trace interpretation was corrected in `docs/AVM1_AVM2.md`: `avmString(std::monostate)` literally returns `"undefined"`, so it cannot prove a failed parent hop. Negative control re-verified the pin failure, then the final build passed fixture sweep 34 fixtures x 2 engines, runtime 1,998 assertions, and CTest 4/4. No MRS-specific branch was added and no user SWF was modified.
- 2026-11-29 (strata-box container): the extended MRS probe showed `Mort#309` on Ruffle but not NSR at root 759, even though both engines ran the root's `Stop` targeting `_root.Mort`. The divergence was the debug-state observer, not playback: NSR stopped walking after 128 instances, and MRS's depth-309 death clip sorts behind 150+ earlier instance keys. Ruffle's reference walk is scalar-bounded (`MAX_CLIP_SCALARS=8192`) and reported the clip; NSR now admits up to 512 placements while keeping each instance's 256-field cap.
  Ruffle-first SWFv3 fixture `avm1-debug-state-deep-placement-demo.swf` places 150 numbered sprite clips ahead of a named clip at depth 900, so the latter is beyond the old cap but well under the reference's scalar budget. The shared duel reported `deep#900.characterId=2` on Ruffle and nothing on NSR before the change; the runtime pin fails on the old cap and passes on the new one. The extended MRS duel `duel-tabidcap2.probe.txt` now has `Mort#309`, `Tableau#1.currentFrame=71`, and root 759 on both sides, with only last-bit scale/rotation noise and the known observer-surface naming/global differences. Fixture sweep 34 fixtures x 2 engines, runtime 2,001 assertions, CTest 4/4.
- 2026-11-29 (strata-box container): the endgame-rung probe first looked like a life-loss divergence: after `goto Tableau1 play=1` NSR reached root 761 and re-placed `Mort`, while Ruffle stayed at 759. It was a worker-navigation ordering bug, not a gameplay rule. Ruffle's `goto_frame_now` applies `Play` before running the destination frame, then queues that frame's DoAction on the player action queue, so an authored `Stop` on the destination wins at the START of the next tick (`../RuffleTrace/core/src/display_object/movie_clip.rs:935`, `:1856`). NSR assigned `paused = !play` after the frame actions and did not queue them at all; running them inline fixed the playhead but moved the `Stop` opcode to the `goto` step. LANDED: `AvmSession::gotoLabel` sets the requested play state and records the destination frame, and `AvmSession::advance` drains those pending root entries at tick entry before the clip execution list runs. Ruffle-first SWFv3 fixture `avm1-goto-play-stop-demo.swf` is MATCH at
  every duel step (`Stop` on the first tick on both engines, root 2), with a runtime pin that fails if the goto resumes past the authored Stop. The targeted `endgame-chimney-probe.txt` now agrees on root 759, `Tableau#1` 14, `VarCheminee#301` 10 and `Mort#309` 1; the full frame-0 `tableau-identity-probe.txt` still ends root 759/paper 0 with only the standing last-bit float and observer-surface differences. Fixture sweep 34 fixtures x 2 engines, runtime 2,005 assertions, CTest 4/4.
- 2026-11-29 (strata-box container): the life-loss ladder root cause was an entry marker surviving a fresh clip instantiation, not a title-specific Tableau swap. Ruffle's `run_goto` builds a NEW child on a rewind and replays its frame-1 `DoAction` (`../RuffleTrace/core/src/display_object/movie_clip.rs:1504`, `:1644`, `:1880`); NSR's `refreshBoundTimeline` reset the playhead of a reused `AvmObject` but kept `__lastAvm1FrameScript == "0"` from the instance that the parent's authored `RemoveObject` had dropped. MRS's `VarFumee1` (sprite 189, placed on `Tableau` frame 1 and removed at 1045) therefore skipped its bare frame-1 `Stop`, advanced to frame 2, and its `SetTarget "../"; GoToLabel "Fumee1"; Play` hijacked the parent: the fine-grained duel had NSR `Tableau` 820/`chien` 28 against Ruffle 2/2. LANDED: the fresh-instantiation branch removes only that marker; a queued entry in the same bind re-stamps it before execution, so the Stop still runs once. Ruffle-first SWFv3 fixtures
  `avm1-parent-loop-child-frame1-entry-demo.swf` (surviving child, already agreed) and `avm1-parent-loop-remove-child-frame1-entry-demo.swf` (the load-bearing removal, NSR pre-fix `c.playing=true` frame 2 vs reference stopped frame 1) pin the rule; `duel-plr-revert.probe.txt` is the negative control and `duel-plr-final.probe.txt` is MATCH at every step. The runtime pin fails with `A removed child re-placed by its parent's loop skipped its fresh frame-1 Stop` on the old build. Shared MRS `duel-lifecyclefix1.probe.txt` and `duel-lifecharfix1.probe.txt` now keep `VarFumee1` parked and end root 759, `Tableau` 796, `Mort` 18, `chien` 1 on both engines; the remaining 10 shared-state pairs are last-bit transform floats plus the standing observer-surface keys. Fixture sweep 34 fixtures x 2 engines, runtime 2,011 assertions, CTest 4/4. No MRS-specific branch was added and no user SWF was modified.
- 2026-11-29 (strata-box container): SWF 4 `ActionCall` (0x9E) now dispatches generic frame-subroutine semantics instead of stopping the action block. The shared SnakeMania frame-0 probe had already aligned through the Play click (root 24 on both); after the click Ruffle ran sprite 157's `call("initSnake")` frame actions and then sprite 120's movement opcodes, while NSR stopped at opcode `0x9e` and left `_root.game` parked at frame 3. Adobe SWF v19 (`docs/swf-spec-19.txt:2214-2223`) defines a popped frame number/label with an optional target prefix, execution of that frame's DoAction in the target clip, a resumable caller, and a no-op when the frame cannot be found; the local Ruffle reference uses the same shape (`../RuffleTrace/core/src/avm1/activation.rs`). Ruffle-first SWF4 fixture `avm1-action-call-demo.swf` pins bare-label `call("sub")`, numeric `call(3)`, and cross-clip `call("helper:sub2")`: the helper publishes x=11/y=22, rotates to 33 during the cross-clip call, then hides
  itself when the original frame-1 sequence resumes. The unfixed NSR failed 5 shared assertions; the fixed NSR passes with the reference. The implementation resolves the right-most `:`/`.` prefix through the existing AVM1 target resolver, uses one-based numeric frames or case-insensitive labels, shares the caller's constant pool, never moves either playhead, and caps recursion at 32. No title-specific opcode branch was added and the user SWF was not modified.
# 2026-12-20 (SWF 5 imported AVM1 startup): malformed optional DefineFont2/3 data no longer marks an otherwise decoded movie incomplete. `Movie::parseTags` preserves the tag warning but lets valid root frame actions execute; a runtime assertion against imported `tell_target` checks that its root `DoAction` initializes `n="root"` before the child target tests. The SWF 5 Ruffle duel moved `tell_target` from red to green and improved from 24/36 to 25/36; seven Ruffle-green fixture mismatches remain (`debug-tmp/ruffle-import/20261220-004856-326522/report.json`). Runtime tests pass this new assertion but still stop at the pre-existing `target_paths/swf4` trace mismatch (778 assertions reached). This is generic optional-font recovery, not a fixture-specific exemption.

# 2026-12-20 (SWF 5 GetURL2 LoadVariables): `ActionGetURL2` with LoadVariables set now reads a local form-encoded response through the existing asset-root-enforced resolver. The target is resolved with the AVM1 timeline target parser; names/values honor SWF text encoding, percent escapes and `+`, and reads are capped at 1 MiB/4096 fields. `form_loader_encoding_2` was added to the imported trace runtime pins: it failed with three `undefined` lines before this change and now matches Ruffle's Windows-1252 output. The full SWF 5 duel moved from 25/36 to 26/36 (`debug-tmp/ruffle-import/20261220-011600-210214/report.json`); six Ruffle-green mismatches remain. Network requests remain disabled.

# 2026-12-21 (AVM1 `_droptarget`): `AvmSession::updateAvm1DraggedObject` resolves the frontmost display target at the current stage pointer, excludes the dragged subtree, and publishes the AVM1 slash path before the release action. `Movie::displayTargetInstanceKeyAtStagePoint` uses bound transforms, timeline hit geometry, button hit states and runtime render items. For an explicitly selected root frame it uses the same clamped `currentFrame - 1` tick as rendering; the global AVM1 clock can refer to the adjacent frame after a seek/stop and previously made `incriminati` miss `/bin`. `avm1-drag-drop-target-swf6-demo.swf` now seeks/stops on frame 2, advances the global clock, then verifies `/dropzone` on release. Both normalized `incriminati` drop traces match Ruffle (`first_div=None`); the user confirms the Yakiniku grill-to-sauce workflow works.

# 2026-12-21 (CXFORMWITHALPHA additive alpha): `movie_shape.cpp` now retains the signed fourth addend in `ShapeColorTransform::alphaAdd`; the PlaceObject decode/bind paths carry it into each `Placement` and runtime render item. `movie_draw.cpp` applies the component after alpha multiplication and composes nested transforms as `parentAdd + parentMul * placementAdd`, including gradient, bitmap, text, morph and button-state content. The debug surfaces report the placement's own `alphaAdd`, and AVM1 `CloneSprite` copies it with the RGB color transform. `alpha-add-transform-demo.swf` pins the -226 transform to the expected composited pixel and scalar; `avm1-clone-playhead-swf4-demo.swf` verifies the source and runtime clone both retain -64. The complete validation run passed 2,615 runtime assertions, CTest 4/4, and 130 fixture pairs on both engines.

# 2026-12-23 (AVM1 nested target-variable name resolution): `AvmSession::resolveAvm1TargetObject` now chooses the lowest-depth matching placed child when instance names collide, matching Ruffle's first-in-render-list lookup. Previously the scan overwrote the candidate for every match and returned the last child. `avm1-nested-duplicate-target-variable-write-demo.swf` has two `brick` instances at depths 1 and 5; an absolute root write to `/brick/face:piece` must navigate only the depth-1 face. The fixture was red on NSR and green on Ruffle before the change; runtime-tests pins both per-depth playheads. Full validation: 2,707 runtime assertions, CTest 3/3 (audio-backend excluded in the container), and 144 fixtures × 2 engines with zero failures. A separate Shanghai Dynasty route still shows a destination-frame child-entry ordering mismatch and remains open in `TODO.txt`.

# 2026-12-23 (AVM1 host root/child frame-tag ordering): During a host-only player pass, `AvmSession::advance` now keeps regular clip entries whose top-level root placement follows the first root `DoAction` queued until the root script runs. `refreshBoundTimeline` propagates that root placement tag order through nested entries, and the drain preserves the normal global player-list path whenever loaded levels are present. A separate root-goto guard keeps a destination root action ahead of nested child entries only when its tag precedes the child's root placement. The generated Button2-driven `avm1-nested-target-variable-navigation-order-demo.swf` failed on NSR before the change: the low-depth `/brick/face:piece` target was written after its frame-1 action, leaving the face on frame 1; Ruffle selected frame 5. The fixture now asserts both face playheads and a `GetVariable` readback. The Shanghai Dynasty seeded board-start duel now initializes the tile faces like Ruffle. Validation: 2,710 runtime assertions, 145 fixtures × 2 engines with zero failures, audio-backend and SWF-format tests passed, and the Release runner/runtime-tests targets built.

# 2026-12-23 (AVM1 `_xmouse`/`_ymouse`): SWF4 `GetProperty` indices 20/21 now read the current stage pointer transformed into the target clip's local coordinate space; no pointer event yields zero. The mapping uses the complete bound placement chain, including nested translation, scale, and rotation, rather than an unset object member. Generated `avm1-mouse-position-swf4-demo.swf` pins root and transformed-child reads before and after a mousemove. Replayed the reported X-tract Paperclip launch/skip/start/mouse route on NSR and Ruffle. Validation: runtime-tests 2,722 assertions, fixture sweep 146 × 2 engines with zero failures, and the Release `native-swf-runner` target rebuilt in `build/` (scalars compiled out; no Release fixture tests).

# 2026-12-23 (AVM1 translated-parent StartDrag): `StartDrag` now converts the stage pointer through the dragged clip's parent's complete bound transform before calculating the grab offset, applying bounds, or writing local `x`/`y`. In X-tract Paperclip, `hand_elastic2` previously jumped from Ruffle's x=66.95 to NSR's x=351.95 (the parent's +285 stage offset); the same hand-follow route now matches Ruffle at x=66.95, 84.95, 55, and 55, with y=395.05 held through horizontal and vertical pointer movement. `avm1-drag-nested-parent-demo.swf` adds a generated runtime pin for a center-locked horizontal drag under a translated parent and a fixed y constraint. Validation: 2,725 runtime assertions, CTest 4/4 (audio backend on the host), 146 fixtures × 2 engines with zero failures, and Release runner/runtime-tests targets rebuilt in `build/` (scalars compiled out; no Release fixture tests).

# 2026-12-24 (8970onsen duel first-div): `refreshBoundTimeline` lets a fresh top-level clip join the regular player pass after the host root's authored `DoAction`, while a fresh nested child's entry remains in that pass ahead of older siblings. Separately, `resolveAvm1SpriteDestination` now treats numeric values <= 0 as unsuccessful AVM1 MovieClip seeks instead of clamping them to frame 1; zero-based `ActionGotoFrame` operands already arrive one-based. The title's `instance18` frame-1 script seeks stopped `_root.a.b` and `_root.a` with values that Ruffle ignores; NSR's old clamp reset them to frame 1 and sent `sc1` down another branch. `avm1-root-fresh-nested-entry-order-demo.swf` and `avm1-goto-zero-noop-demo.swf` pin the two behaviors. The root-22 and root-23 duel windows now match; root 23 has 1,594 normalized rows and `first_div=None`. Both engines retain `a=52`, `b=510`, and report `mpoint=510`, `mpointb=52` at root 23. Evidence: `debug-tmp/duel-audit/onsen/duel-root-entry-final2.probe.txt` and `duel-goto-zero-state-fixed.probe.txt`. Validation: runtime-tests 2,750 assertions, Debug CTest 3/3 (audio-backend excluded in the container), and full fixture suite 150 fixtures × 2 engines with zero failures. Release `native-swf-runner` and `runtime-tests` targets rebuilt in `build/`; cache confirms Release with diagnostics and timing off. Release fixture tests were not run because scalar support is compiled out.

# 2026-12-24 (alphabase56 fresh nested AVM1 subtree): The menu → Play → demo-room → Up → Right route rendered a projectile on NSR before any SPACE input, while Ruffle did not. The startup subtree walk exceeded its depth budget before binding the new `perso/marche` descendants (`corps/tire` and `degrad`); the unparked tire animation produced a shot before SPACE. `refreshBoundTimeline` now restarts recursive subtree binding at each fresh clip before its frame entries and numbers descendants depth-first. `avm1-fresh-parent-rebinds-nested-subtree-demo.swf` re-places a parent over a nine-link chain: the negative control returned `mark=0` on pre-fix NSR while Ruffle returned `mark=1`; the fixed runner passes on both.
  `avm1-button2-nested-target-keypress-swf4-demo.swf` pins the nested target and absence of a shot before SPACE. Replaying the no-SPACE route after the change removes the projectile and matches Ruffle's rendering. The trace matches through 18,896 normalized actions; `first_div=18897` is the independent frame-entry order of `gentil.x0y0.rotat.move.perso.marche.degrad` versus `scene.objets.x0y1.instance9`'s Stop, not the missing tire subtree. Final validation: 2,757 runtime assertions, CTest 4/4, 152 fixtures × 2 engines with zero failures, and Release runner/runtime targets rebuilt in `build/` with diagnostics and timing off; Release fixture tests were not run because scalar support is compiled out.

# 2026-12-24 (alphabase56 high-DPI renderer): `resolveStageSamples` was the largest render cost: at
  650×550 with `samples=4`, Release profiling measured about 8 ms drawing and 5.8 ms resolving the
  extra 2×2 sample grid. When output density is at least 1.25× the SWF stage in both dimensions,
  `Movie::render` now uses output-resolution QPainter antialiasing instead of applying a sample grid
  on top of already-dense physical pixels. This applies to High-or-better modes (`samples>=4`); Low,
  Medium, explicit point sampling, and below-threshold output keep their existing path. The 60-frame
  Release benchmark improved from 1036 ms (17.27 ms/requested frame, render 899.6 ms) to a five-run
  median of 738 ms (12.30 ms/requested frame, render 601.6 ms), with advance time unchanged. The
  900×898 no-SPACE duel frame still has no projectile; framecmp against Ruffle rises from 0.2% to
  0.9% changed pixels due to edge-coverage differences. A 2×1 supersample plus vector-AA alternative
  was ruled out: 34.23 ms/requested frame for only 0.1 percentage-point better framecmp. Evidence:
  `debug-tmp/alphabase56/perf/`. Validation: 2,757 Debug runtime assertions, Debug and Release CTest
  4/4 each, and the fixture suite 152 fixtures × 2 engines with zero failures. Release runner and
  runtime targets were rebuilt in `build/` with diagnostics/timing off; Release fixture tests were
  not run because scalar support is compiled out.

# 2026-12-25 (native-stage display and StageQuality controls): The live worker now renders at the
  SWF's authored stage dimensions, independent of the window or monitor pixel density. Presentation
  is a separate display transform with Unscaled (100%), Zoom to Fit, Stretch to Fit, and Crop to Fit;
  letterbox background, Force preference, and all eight StageQuality choices are exposed in View.
  Desktop presentation now uses filtered image scaling instead of nearest-neighbor enlargement,
  without changing the rendered stage image or script-visible StageQuality. High-or-better coverage
  samples remain active for high-density renders unless the bounded scratch surface would exceed
  33,554,432 pixels. StageQuality tokens preserve 8x8/16x16 Linear variants through AVM quality
  state, save/restore, and worker messages; the software sample resolver performs the linear
  variants in software.
  User confirmation on 2026-12-26: the live scaling and selected quality settings work and look
  good; no user-requested visual follow-up remains. Pixel-level parity with Ruffle's production
  renderer remains a separate technical question.
  The old local RuffleTrace `SwBackend` is custom diagnostic code, not a production Ruffle backend,
  so its raster behavior is not used as parity ground truth. The software implementation still needs
  a direct comparison with Ruffle's production renderers. Force is persisted, but AVM2
  `Stage.scaleMode` requests are not yet implemented, so that toggle currently has no movie-side
  effect. Release runtime-tests pass 2,782 assertions, and Debug CTest passes 5/5. The diagnostics-
  enabled dual-engine fixture sweep passes 160 fixtures × 2 engines with zero failures. The Release
  runner/runtime targets were last rebuilt in `build/` with diagnostics and timing off; a final
  rebuild after the AVM1 ordering change is still required, and Release fixtures remain omitted.

# 2026-12-25 (alphabase56 Goto-bound child pass): `reorderAvm1GotoBindEntries` ties newly bound
  descendant placement entries to their Goto destination's player-pass sequence and ordering slot,
  rather than promoting every preassigned clip sequence globally. It fixed the initial
  `first_div=34,910` split: Ruffle's `rotat/move` first-frame entries precede `x0y1`'s destination
  Stop. At the time, a further split remained at 76,313; the follow-up below records its resolution.
  A broad timeline sort was rejected because it reordered an unrelated existing child entry.
  `avm1-goto-preassigned-child-player-pass-order-demo.swf` is a direct self-Goto control and passes
  at Ruffle's `order=32` on both engines. SwfWalker validates its FWS v3 framing, two root/sprite
  frames, and complete tag stream. The earlier CTest 5/5 and 160-fixture sweep were before the later
  ordering and audio decoder changes; see the final verification below.
  Follow-up: the `first_div=76,313` detached-child split was fixed by checking the full timeline
  placement chain when a deferred frame entry drains. The next split required separate cohort
  ordering: already-live child entries remain before the destination DoAction, fresh placements
  born on that destination frame follow it, and sibling ties use authored placement paths. The
  detached-ancestor and live-GotoLabel fixtures both pass on NSR/Ruffle. The final Alphabase56
  menu → demo-room → Up → Right → SPACE probe now matches all 126,478 normalized actions
  (`first_div=None`). Sound-event snapshots match at every sampled step (0 before/after the menu
  hovers/clicks, 4 during the center pass, 1 on SPACE). Final Debug validation passes 2,789
  runtime assertions, CTest 5/5, and 163 fixtures × 2 engines. Release `native-swf-runner` and
  `runtime-tests` were rebuilt in `build/` with `NSR_ENABLE_DIAGNOSTICS=0`; Release runtime-tests
  pass 2,789 assertions. No Release fixture tests were run. The user confirms live audio no longer
  cuts out; the route's event snapshots are aligned.

# 2026-12-25 (alphabase56 SWF ADPCM amplitude): `decodeSwfAdpcm` now uses Ruffle's 3-bit step-index
  adjustment table (`[-1, -1, 2, 4]`) instead of the smaller `[-1, -1, 1, 2]`. The reported SWF has
  13 mono 11.025 kHz `DefineSound` assets, all using 3-bit ADPCM; the mistake therefore attenuated
  the title's event sounds despite the shared output mixer being normal in other games. For
  `asset188`, replaying the payload with Ruffle's table raises the decoded RMS from about 93 to
  4,547 and peak from 714 to 32,768 (the independent FFmpeg decode agrees after its leading
  predictor sample). A generated 3-bit runtime pin checks the exact predictor sequence 8, 19, 32,
  48. Debug runtime-tests pass 2,783 assertions, CTest 5/5, and the dual-engine fixture suite passes
  160 × 2 with zero failures. The user confirms the current live build no longer cuts out; the
  SWF contains 160 stream headers but no `SoundStreamBlock` tags. Release
  `runtime-tests` and `native-swf-runner` were rebuilt in `build/` with diagnostics/scalars off;
  Release runtime-tests pass 2,783 assertions. No Release fixture tests were run.

# 2026-12-26 (alphabase56 room-transition timeline traversal): `refreshBoundTimeline` now caches
  each immutable frame's authored placement order for the duration of a refresh. Its sequence
  prewalk also memoizes repeated nested visits by timeline/frame, exact local tick, child-list
  revision, and placement lifetime; authored unplacements and fresh placements invalidate the
  relevant parent/child stamps. Static non-sprite placements are skipped because they cannot
  own a timeline. The final Release timing-only profile reduced Play→game from 281.8 to 259.3 ms
  (4,713 AVM1 actions) and the next-room tick from 290.8 to 258.8 ms (4,696 actions). The full
  refresh fell 210.3→179.6 ms and sequence assignment 35.3→9.1 ms; the subtree refresh remained
  about 51.9 ms. A separate 25-shot route sampled a post-transition render at 46.2 ms. The
  unprofiled route was 14.42 s after the change versus the earlier 14.48 s baseline, so the
  per-tick profile is the clearer comparison. The exact SPACE duel still matches 130,633 raw and
  126,478 normalized AVM1 records with `first_div=None`; its remaining scalar diff is the existing
  root entry count/playing pass and small twip-precision family. Debug validation: 2,789 runtime
  assertions, CTest 5/5, and 163 fixtures × 2 engines. Release validation: 2,789 runtime
  assertions and CTest 5/5 with diagnostics/timing off; no Release fixture tests. Evidence:
  `debug-tmp/alphabase56/nsr-room-move-frame-profile-sequencecache-filter-release.worker.log`,
  `duel-space-after-demo-final-debug-keepgoing.probe.txt`, and
  `duel-room-move-frame-final-release.probe.txt`. A live capture is still needed to determine
  whether the user's roughly half-second entry hitch includes GUI scheduling beyond the profiled
  simulation/render costs.

# 2026-12-26 (alphabase56 Release debug-bounds surface): when
  `NSR_ENABLE_DIAGNOSTICS=OFF`, the synthetic per-instance debug bounds, debug positions, and
  placement child surface no longer run on each timeline refresh. The second identity-chain bounds
  walk is omitted as well; the separate `__timelineAvm1BoundsWidth/Height` values remain updated
  for AVM1 `_width`/`_height`. Debug builds keep the full diagnostic surface. In timing-only Release
  profiles, the 4,713-action Play→game tick measured 185.3–201.5 ms instead of 259.3 ms, and the
  4,696-action next-room tick measured 185.2–190.5 ms instead of 258.8 ms. `timeline_refresh`
  measured 157.5–172.3 ms versus 231.5 ms before the gate. The SPACE duel still reports 130,633
  raw and 126,478 normalized AVM1 records with `first_div=None`. Debug runtime-tests pass 2,789
  assertions, Debug CTest passes 4 non-audio tests plus the host audio-backend test, and
  `tests/fixture_tests.py --runner both` passes 163 fixtures × 2 engines with zero failures. The
  final Release runner and runtime-test targets build with diagnostics/scalars and timing off; no
  Release fixture sweep is run. An exploratory Release runtime-tests invocation reaches debug-state
  bounds/transform pins whose synthetic values are intentionally omitted or fall back when
  diagnostics are disabled; the actual AVM1 bounds fields remain active. Release scalar-dependent
  runtime tests are therefore not used as a green gate. Evidence:
  `debug-tmp/alphabase56/nsr-room-move-debugbounds-off-{release,repeat-1,repeat-2}.worker.log`,
  `debug-tmp/alphabase56/duel-room-move-debugbounds-off-firstdiv.probe.txt`, and
  `debug-tmp/alphabase56/duel-room-move-debugbounds-off-release.probe.txt`.

# 2026-12-26 (AvmSession ownership and Alphabase refresh optimization): generic
  session runtime files now use the `avm_session*` prefix and the C++ type is
  `AvmSession`; existing `session_avm1_*` units already named for AVM remain in
  place. CMake, includes, and source-path references are updated. `docs/VM_REFACTOR.md`
  records the intent to keep future AVM3/NES hosts separate.
  `findAvm1TargetSession` now resolves a normal single-level timeline target by
  its `__timelineInstanceKey` through the owning instance map, retaining the
  recursive fallback for loaded levels, detached objects, and button-state
  clips. The matched Release opcode profile saw 163/0 and 162/0 fast-path/fallback
  calls; sampled ticks fell from 178.7/185.2 ms to 162–173 ms.
  The larger win is the AVM1 bounds fold: Release no longer re-walks every placed
  subtree to stamp `_width`/`_height`. A single pass propagates each node's
  self-bounds to live ancestors using the same composed fixed matrices, Twips
  rounding, and relative-depth limit. Diagnostics-enabled builds compare its
  values against the retained direct fold with assertions. `AvmObject::set`
  also skips unchanged primitive/shared-pointer writes while preserving bitwise
  floating-point distinctions and text-setter side effects; the bounds walker
  uses stack arrays for its four corners instead of allocating a `QVector` per
  shape. Three matched timing-only Release runs measured 106–111 ms for the
  4,713/4,696-action ticks and 92–95 ms in timeline refresh, versus 162–173 ms
  and 146–157 ms before the bounds fold (231.5 ms refresh before the
  diagnostic-bounds gate). The
  frame-bind-equivalence memoization experiment hit 71/0 and 69/1 but was neutral
  and reverted. Runtime-tests pass 2,789 assertions and Debug CTest passes 5/5;
  the full fixture sweep with the new Debug cross-check passes 163 fixtures × 2
  engines with zero failures. The exact SPACE duel still matches 130,633 raw
  and 126,478 normalized AVM1 records (`first_div=None`). User confirms the live
  audio no longer cuts out and the quality settings look good.
  The final `build/` Release runner and runtime-tests targets rebuilt with
  diagnostics/scalars and timing off; non-runtime Release CTest passes 3/3,
  and Release fixture tests were not run.
  Evidence: `debug-tmp/alphabase56/nsr-room-move-opcost-target-owner-fastpath.worker.log`,
  `nsr-room-move-opcost-target-owner-repeat-{1,2}.worker.log`, and
  `nsr-room-move-noopset-{1,2,3}.worker.log`,
  `nsr-room-move-noop-array-{4,5,6}.worker.log`, and
  `duel-space-after-demo-final-avmsession-refresh.probe.txt`.

# 2026-12-26 (alphabase56 live backpressure and east-room input): the route with
  two actual north clicks followed by an early east-room click (`room-east-clicked-north.probe`)
  matches normalized AVM1 traces at both the first and fifth post-click frames: 28,112 and
  18,611 rows respectively, `first_div=None`. At the deterministic early east click, NSR's input
  log reports `buttonTarget=0`; the matching traces show no AVM1 action divergence. This probe
  does not expose Ruffle's hit target, so it does not establish target parity. GUI-side
  `worker.protocol` tracing showed `pendingTickSeconds`
  growing past 158 seconds under backpressure (the worker advances and renders one frame at a
  time, but retained all elapsed wall time). `WorkerClient::advance` now caps that pending time
  to one movie frame. When the worker is slower than the requested frame rate, playback therefore
  runs at its sustainable rate instead of building an unbounded stale-time backlog. Runtime
  pacing pins cover saturation, ordinary accumulation, and zero speed. A post-change live Debug
  GUI trace recorded 609 tick dispatches with zero pending seconds after dispatch; that trace
  build included input logging and measured 1.05–1.32 s ticks plus about 60 ms rendering, so it
  is a backpressure check, not a Release speed claim. Release timing-only route profiles still
  show roughly 101–130 ms for the entered-game ticks and 86–114 ms in timeline refresh; further
  refresh optimization remains separate work. Evidence: `debug-tmp/alphabase56/duel-room-east-clicked-north.probe.txt`,
  `nsr-room-east-clicked-north.worker.log`, `nsr-room-east-steady-profile.worker.log`,
  `nsr-room-east-opcode-profile.worker.log`, and `debug-tmp/input-trace.log`. The final Release
  runner/runtime-tests targets were rebuilt with diagnostics and timing off; its four non-runtime
  CTest checks pass. Debug runtime-tests and CTest pass, and `tests/fixture_tests.py --runner both`
  passes 163 fixtures × 2 engines with zero failures. Release scalar fixture tests were not run.
