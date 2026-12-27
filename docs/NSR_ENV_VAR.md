# NSR environment switches

Every `NSR_*` switch this engine reads. Trace switches are debug-output only: they never change engine
behaviour, so a diagnostic run needs no fixture gate. Probe routes pass them per engine on the route's
`[env]` line (`debug-tmp/PythonTools/probe_runner.py` sends `[env]` values to the worker unchanged), e.g.

```
[env]
nsr = NSR_LOG_LEVEL=debug NSR_TRACE_VAR=oldtime NSR_TRACE_AVM1_OPCODES=1
ruffle = RUFFLE_TRACE_AVM1=1
```

Shell runs set them the usual way: `NSR_TRACE_VAR=oldtime ./build-container/native-swf-runner --game ...`.
`NSR_LOG_LEVEL` gates the logger itself (`debug` prints the scoped records below; without it the trace
records are suppressed): `src/main.cpp:449`, `src/worker.cpp:78`.

## AVM1 execution (`src/session_avm1_actions.cpp` unless noted)

| Switch | Value | What it prints | Site |
| --- | --- | --- | --- |
| `NSR_TRACE_AVM1` | set | broad AVM1 execution records, including successful and unresolved `ActionCall` frame-label lookups (the latter include the target and retained label aliases) | `:1281` region |
| `NSR_TRACE_AVM1_OPCODES` | set | the per-step stream `[avm1.step] offset= opcode= stack= functionDepth= target= root=` — the duel probe's opcode trace | `:3441` |
| `NSR_TRACE_AVM1_ENTRY_QUEUE` | set | the deferred frame-script queue: push/handoff/drain-transfer/drain records now also carry `execPass` (player-execution eligibility bit), `drainMode`, and the owning queue address (`queue=`/`from=`/`into=`) | `:41-70` plus `avm_session_playhead.cpp` handoff, `avm_session_timeline.cpp` push, `session_avm1_actions_navigation.cpp` goto pushes |
| `NSR_TRACE_AVM1_TIMELINE_SCRIPTS` | set | which frame-script sets run and their script counts | drain/exec sites |
| `NSR_TRACE_AVM1_TARGET_CONTEXT` | set | `SetTarget`/`GetTarget` resolution records, now including the pushed `path=` string before `base=`/`selected=` | `session_avm1_actions_runtime.cpp` SetTarget site |
| `NSR_TRACE_VAR` | comma-separated **name needles** (e.g. `oldtime` or `oldtime,/:lq`) | `[avm1.var] offset=NN read|write=<name> value=<v> in=<target path>` for every variable load/store whose name contains a needle — the way to pin a value divergence such as the `ifBranchOrJump` at offset 26 of `tag #00015 scope=sprite:108` in `rabbitkiller.swf` | `:295-303` (`traceVarMatch`), logged at `:1886-1901` (`VmOpcode::LoadVariable`/`StoreVariable`) |
| `NSR_TRACE_AVM1_GETTIME` | set | `[avm1.time] GetTime value=<u32> target=<path>` for each AVM1 `GetTime` read, useful for time-sensitive branch investigations | `src/avm_session.cpp:54-59` |
| `NSR_TRACE_AVM1_COLLISION` | set | reads of the pinned collision globals (`target`, `ballx`, `pad…`, `treffer`…) | `:274-292` |
| `NSR_TRACE_AVM1_LEVEL_PROPERTIES` | set | level-clip property reads and the `0x96` pushes (`[avm1.level.value] offset= pushed=`) | `:264-273`, `:1273-1281` |
| `NSR_TRACE_AVM1_HITTEST` | set | hit-test decisions | button/hit sites |
| `NSR_TRACE_AVM1_NAVIGATION_PROFILE` | set | `GotoFrame`/`Play` seek costs (`[avm1.navigation.profile] level target= from= to= play=`) | seek site |
| `NSR_TRACE_TIMELINE_BIND_SKIP` | set | placements the display-list bind skipped | `:518`, `:824` |
| `NSR_PROFILE_AVM1_OPCODE_COSTS` | set | opcode cost profile (timing only, never trace order) | `:1683` region |
| `NSR_AVM1_RNG_SEED` | number | seeds NSR's AVM1 `random` to match the reference's seeded runs (duels set it on both sides) | `src/avm_session.cpp:94-97` |

## Timeline and display

| Switch | Value | What it prints | Site |
| --- | --- | --- | --- |
| `NSR_TRACE_TIMELINE` | set | the playhead walk: frame entries, clip execution, refreshes; also the per-session `[session.entry] entry guard` line (`playerFrameEntry`, `forced`, `paused`, `pauseReason`, `playing`, `entries`) at the `avm1FrameEntries` increment | `src/avm_session_playhead.cpp:127`, `src/avm_session.cpp:972`, `src/movie_draw.cpp` |
| `NSR_TRACE_ENTRY_CREDIT` | set (diagnostic only) | the ONE host-placed `__avm1ClipFrameEntries` increment: path, character id, frame count, prior entries, delta, sequence pair, exec-pass stamp, live `playing`, current frame, `advanceChildren` | `src/avm_session_timeline.cpp:1398-1414` |
| `NSR_TRACE_TIMELINE_TAGS` / `_PLAYER` / `_GEN` / `_MRS` / `_TIMER` / `_LEO` / `_SUBTREE` / `_INSTANCE` / `_RABBIT` | set (narrow filters) | the same walk restricted to tag ids, the player frame, the timer clip (id 157), the `leo56`/`rabbitkiller` instance shapes, or one subtree | `src/avm_session.cpp:2549-2671`, `:3597`, `:3604`, `src/movie.cpp:149` |
| `NSR_TRACE_BINDINGS` | set | display-list binding and the instance name/matrix pairs | bind sites |
| `NSR_TRACE_DISPLAY_MATCH`, `NSR_TRACE_DRAW`, `NSR_TRACE_BUTTON_RENDER`, `NSR_TRACE_BUTTON_SCAN`, `NSR_TRACE_SHAPE`, `NSR_TRACE_TEXT`, `NSR_TRACE_MORPH`, `NSR_TRACE_COLLECT` | set | renderer-side records (draw list, shapes/text/morphs, button hit scanning) | `src/movie_draw.cpp`, `src/movie_tags.cpp`, `src/movie_text.cpp` |
| `NSR_DISABLE_ANTIALIASING` | set | Force point coverage for vector comparisons while leaving the AVM StageQuality value unchanged. Desktop presentation uses filtered scaling when the native-stage image is resized for the widget. | `src/movie.cpp`, `src/movie_draw.cpp`, `src/display.cpp` |

## Runner, worker and input

| Switch | Value | What it prints / does | Site |
| --- | --- | --- | --- |
| `NSR_LOG_LEVEL` | `error`…`debug` | logger verbosity; every trace switch above needs `debug` | `src/main.cpp:449`, `src/worker.cpp:78` |
| `NSR_DUMP_SWF` | path | writes the decoded SWF structure for inspection | `src/main.cpp:1312-1315` |
| `NSR_SCREENSHOT` | path | writes one frame's PNG (the probe's `shot` step is the worker path; this is the CLI path) | `src/main.cpp:1860-1862` |
| `NSR_DEBUG_LABEL` | text | tags a debug build/label string into records | `src/main.cpp:1752-1753` |
| `NSR_SMOKE_TEST` | set | runs the built-in smoke path | `src/main.cpp` |
| `NSR_RECORD_INPUT` / `NSR_REPLAY_INPUT` | path | records (`enqueueInput`) then re-fires a click/hover route at its recorded simulation frames | `src/avm_session.cpp:110-112`, documented in `src/avm_session.h:154-155` |
| `NSR_PROBE_BUTTON_GRID` | set | scans button states over a grid and reports each (`bid=`/`tries=` solving in the probe routes) | `src/main.cpp:1673-1676` |
| `NSR_TRACE_INPUT` | set | input events, hover/press state and the `advance(0.)` button transitions | `src/main.cpp`, `src/session*` |
| `NSR_TRACE_WORKER_TIMING` | set | worker per-step timing and GUI worker-scale logging; GUI runs write `debug-tmp/worker-timing.log` unless `NSR_TRACE_INPUT` selects the combined input log | `src/main.cpp:471`, `src/worker_client.cpp:221`, `:255` |
| `NSR_PROFILE_FRAMES` | set | per-frame timing profile | `src/avm_session_playhead.cpp:127`, `src/avm_session.cpp:972` |
| `NSR_TRACE_AUDIO`, `NSR_TRACE_OFFLINE`, `NSR_STARTUP_METHOD_CAP`, `NSR_AVM1_SCHEMA_DIR` | set/path | audio backend records, offline-navigation records, AVM2 startup cap, and the AVM1 schema directory override | `src/runtime_audio_mixer.cpp`, `src/avm2.cpp`, `src/avm1_schema.cpp:23` |

The GUI also exposes **Run → Record Inputs**. It is disabled until a movie is
loaded; selecting it chooses/truncates a JSONL file, restarts the current SWF,
and records accepted input events with the monotonic simulation frame, event
type, coordinates, pressed state, modifiers, and text-input flag. A permanent
status-bar indicator shows the output filename and latest recorded input; hover
over it for the full path. Selecting the action again stops recording. The
`NSR_RECORD_INPUT` environment variable remains available for headless workers.

## AVM2 / ABC (`src/avm2.cpp`)

`NSR_TRACE_CALLS`, `NSR_TRACE_METHOD`, `NSR_TRACE_METHOD_ABC`, `NSR_TRACE_METHOD_CLASS`,
`NSR_TRACE_CLASS_LINKAGE`, `NSR_TRACE_LINKAGE`, `NSR_TRACE_TRAITS`, `NSR_TRACE_SCOPEOBJECT`,
`NSR_TRACE_PROPERTY`, `NSR_TRACE_RESULT_PROPERTY`, `NSR_TRACE_EVENT_DISPATCH`, `NSR_TRACE_PROVIDER`
— one record family each for AVM2 dispatch, method entry, linkage/traits resolution and property access.

## Reading a divergence off these records

1. Run the route on the suspect side only (`--runner nsr`) with `NSR_LOG_LEVEL=debug` plus the opcode trace,
   so `offset=`/`opcode=` lines line up with the `swf_tag_walker.py` payload offsets of the failing block.
2. Add the needle trace that owns the operand: `NSR_TRACE_VAR=<name>` for a variable, `NSR_TRACE_AVM1_LEVEL_PROPERTIES`
   for a clip property, `NSR_TRACE_TIMELINE_TIMER`/`_RABBIT` for the pinned instance shapes.
3. Compare the printed value against the reference's decision — the reference's own opcode stream shows which
   branch it took, so a taken-vs-fall-through pair names the value that differs.

RabbitKiller's seed-13 trace moves from `first_div=15` to `first_div=35` when NSR drains pending local level loads after
each `AvmSession::advance`, matching the Ruffle worker's `run_until_stalled()` boundary after `Player::tick`. The latter
run makes `_level3` available at the `levels-ready` checkpoint. An opt-in `GetTime` trace measured NSR's first two
child reads at 1250 ms and 4952 ms (3702 ms apart); the archived Ruffle values were 7569 ms and 7654 ms (85 ms apart,
fake-time offset 0). NSR parses each local `_levelN` SWF before publishing it; Ruffle's `load_movie_into_clip` future
fetches and installs the movie, then preloads with a 1 ms budget per executor pass (`../RuffleTrace/core/src/avm1/activation.rs:1298-1310`,
`../RuffleTrace/core/src/loader.rs:688-780, 1725-1860`). The branch exposes elapsed loading cost. Do not pin a branch
outcome or add a RabbitKiller timer exception.

## Clearing artifacts

Trace output goes to the run's `debug-tmp/**.worker.log`; clear `debug-tmp/` contents when the artifacts are
no longer needed, preserving `.gitkeep` (`AGENTS.md`, Repository Safety).
