# Workflow tools for strata-box builds

This file records the Ubuntu build environment for NativeSwfRunner. `CODEX.md` describes the Fedora
host workflow; `CLAUDE.md` points here for the Ubuntu build details.

## 1. The container is not the host

`strata-box` is a plain Ubuntu 26.04 LTS container (glibc 2.43) that shares
`/var/home/Spidey1980` with the Fedora host. Codex's command shell runs on the host, so enter the
container for CMake configuration, compilation, and C++ runtime tests with
`distrobox enter strata-box -- ...`. The container itself has no `distrobox` or `podman`; do not
nested-enter it. Source edits, Git operations, and Python tools can run directly from the host.
Nothing in the container needs the host runtime mount, so the Podman sticky-bit workaround in
`READ_ME_FOR_CODEX.md` does not apply to container builds.

## 2. One-time tool bootstrap (apt, passwordless sudo)

```bash
distrobox enter strata-box -- sudo apt-get update
distrobox enter strata-box -- sudo apt-get install -y --fix-missing \
  git cmake ninja-build g++ pkg-config python3 \
  zlib1g-dev liblzma-dev qt6-base-dev qt6-multimedia-dev qt6-declarative-dev
distrobox enter strata-box -- sudo apt-get install -y llvm-22-dev
```

Notes that cost a session to learn:

- Plain `apt-get install` aborts on unrelated held packages (`perl` triggers a 404 on the security
  mirror); `apt-get update` first and `--fix-missing` after makes the install go through.
- `find_package(ZLIB)` and `find_package(LibLZMA)` in `CMakeLists.txt` need `zlib1g-dev` and
  `liblzma-dev`; the Qt runner needs `qt6-base-dev` (Widgets/Network) and `qt6-multimedia-dev`
  (Multimedia, which also pulls `qt6-declarative-dev`).
- `find_package(LLVM REQUIRED CONFIG)` is unconditional even though native AVM1 compilation is
  disabled: `src/native.cpp` includes `llvm/ExecutionEngine/Orc/LLJIT.h`. The host Fedora build
  linked `libLLVM.so.22.1`, so `llvm-22-dev` is the matching choice in the container: headers at
  `/usr/include/llvm-22`, CMake config at `/usr/lib/llvm-22/cmake`. Older `llvm-*-dev` versions also
  exist; 22 matches the host best.
- SwfWalker, CodexMiniHarness, and other PythonTools in debug-tmp have already been made, check those folders before handrolling a new tool. 

## 3. Build and test in the container

Use `build-container/` as the **Debug** daily-driver tree. It is gitignored and currently configured
with Unix Makefiles and `CMAKE_BUILD_TYPE=Debug`; keep the separate `build/` tree as **Release**.
Run CMake, `make`, and the C++ runtime test binary inside `strata-box`; the generated Makefile uses
the CMake executable available there. The command block below can be run from the host shell:

```bash
distrobox enter strata-box -- bash -lc '
  cd /var/home/Spidey1980/GithubProjects/NativeSwfRunner &&
  mkdir -p debug-tmp/cmake-stubs/lib &&
  ln -sfn /usr/lib/x86_64-linux-gnu/libLLVM.so.22.1 debug-tmp/cmake-stubs/lib/libLLVM.so &&
  cmake -S . -B build-container -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Debug \
    -DLLVM_DIR=/usr/lib/llvm-22/cmake \
    -DCMAKE_CXX_FLAGS="-L$(pwd)/debug-tmp/cmake-stubs/lib" &&
  make -C build-container native-swf-runner runtime-tests &&
  QT_QPA_PLATFORM=offscreen ./build-container/runtime-tests tests/fixtures
'
```

The directory and symlink commands prepare the LLVM linker alias required by this Ubuntu package
layout after installing `llvm-22-dev`. The remaining commands configure and build the runner and C++
runtime tests, then run `runtime-tests`. The executable is `build-container/native-swf-runner`.

Do not configure `build-container/` as Release. After a significant fix is kept in Debug, update
the separate Release build with `cmake --build build --target native-swf-runner runtime-tests -j6`.
`build.sh` configures and builds `build/` as Release; it is not the Debug iteration command.

- The `-L` directory holds a `libLLVM.so` symlink to `/usr/lib/x86_64-linux-gnu/libLLVM.so.22.1`.
  Ubuntu names the library `libLLVM.so.22.1`, so the bare `LLVM` entry in
  `target_link_libraries(nsr_core … PRIVATE LLVM)` resolves to `-lLLVM` and needs that alias.
- Regenerate fixtures with `python3 tests/make_fixtures.py` when fixture sources change, and emit
  assertions with `python3 tests/emit_assertions.py` when assertions change. `audio-backend` talks
  to host audio, so run it on the host rather than counting a container audio denial as a pass.

## 4. Headless run and inspect commands

```bash
QT_QPA_PLATFORM=offscreen ./build-container/native-swf-runner --inspect path/to/movie.swf
QT_QPA_PLATFORM=offscreen ./build-container/native-swf-runner --debug-frames 120 path/to/movie.swf out.png
QT_QPA_PLATFORM=offscreen ./build-container/native-swf-runner --benchmark path/to/movie.swf 500
QT_QPA_PLATFORM=offscreen ./build-container/native-swf-runner -nocompile …
QT_QPA_PLATFORM=offscreen ./build-container/native-swf-runner --make-runnable movie.swf game.nsr-run
```

`--debug-frames` takes a frame count, the SWF, and an optional output PNG written after the sweep;
`--benchmark` takes the SWF first and prints `simulation_ticks`, `avm1_action_dispatches`,
`abc_opcode_dispatches`, `advance_ms` and `render_ms`. `--debug-frames` honors
`NSR_DEBUG_LABEL=<label>` to navigate before sweeping and stops when the session pauses.

The GUI is `./build-container/native-swf-runner`, optionally followed by a `.swf` or `.nsr-run`
path. Options → Auto-pause on focus loss is checked by default and persists in QSettings as
`runner/autoPauseOnFocusLoss`; clear it when external tooling or screenshots would otherwise pause
playback. Environment variables are assigned before the executable, not passed as arguments:

```bash
NSR_TRACE_INPUT=1 ./build-container/native-swf-runner "SWF GAMES/I-Pong/i-pong2.swf"
```

`./native-swf-runner NSR_TRACE_INPUT=1` instead asks the runner to open a file literally named
`NSR_TRACE_INPUT=1`, which is why it reports no such file. With `NSR_TRACE_INPUT=1`, GUI input is
appended to `debug-tmp/input-trace.log` relative to the launch directory, so launch from the project
root (or create `debug-tmp` in the directory you launch from).

## 5. Headless interactive driver: the worker protocol

`--worker <movie>` is the headless JSON line protocol on stdin/stdout; it is the practical way to
feed key/mouse actions to a title and get screenshots without a window. It is also the reason
`--debug-frames` sweeps exist: one process keeps the parse, the display list, and the audio state
warm across the whole capture.

Commands: `negotiate {"frames":"png-binary|raw-rgba8888"}`, `tick {"seconds":…,"speed":…}`, `render`,
`input {"event":"mouse|key:NAME","x":…,"y":…,"pressed":bool,"modifiers":…}`, `pause`, `resume`,
`focus`, `resize {"width":…,"height":…}`, `goto {"label":…,"play":bool}`, `debug-state`,
`save`/`restore`, `quit`. `input` also advances with `advance(0.)` so a button transition's action
list runs on arrival.

Replies are JSON lines; a `render` reply `{"type":"frame",…}` is followed on stdout by a binary
frame: a line `@FRAME <byteCount>`, then exactly that many payload bytes. Read the JSON line, then
the marker line, then `read(byteCount)` — the ordering is why the drivers below look fiddly. `ready`
advertises `frameFormats`; `png-binary` payloads are PNG images, while `raw-rgba8888` payloads are
`width*height*4` tightly packed RGBA bytes declared by the preceding frame reply. The GUI negotiates
raw frames automatically; probes and legacy clients keep using PNG.

`debug-state` returns `tick`, a `digest`, and `scalars`: every runtime movie-clip property as a key
such as `avm1.clip._root.a.seil.currentFrame` or `…visible`. Diffing those scalars between steps
names the placement that changed instead of guessing from a screenshot.

The current convention is **one probe script and one driver for both engines**:
`debug-tmp/leo56/leo-probe.txt` carries the route as `[env]` trace switches per engine, `[points]`
named click spots, `[poll]` debug-state selectors, `[wait]` WaitForSettle/WaitForChange rules
(`tick=` frames per poll, `max=` polls, `stable=N` or `changed=1`), and `[steps]` in order
(`tick`, `click`, `hover`, `wait`, `solve` = hover/press/release with `bid=` and `tries=`,
`dump`, `shot`, `trace`). `debug-tmp/leo56/probe_runner.py --file <probe> --runner nsr|ruffle
--tag <tag>` drives either engine from it and writes `<engine>-<tag>.probe.txt` observations beside
`<engine>-<tag>.worker.log`. Both sides step, wait and poll the same way, so a difference between
the two observation logs is an engine difference rather than a route difference.

`--runner both` runs the duel: one process holds both workers, sends each step's inputs and tick
budgets to both, polls both `[wait]` rules at the same frame counts and stops when both stop, and
after each step prints one `[compare …] verdict=MATCH|DIFF reasons=[opcodes|poll|state]` line naming
the first opcode-stream difference (Adobe's action names, transcribed from the locked spec dump), the
shared normalized scalar difference, and an `observer-surface` advisory for keys only one engine
names — key sets are reported, never compared, so two different debug surfaces can neither invent nor
hide a state difference. `--upto N` slices the route so a rung can stop at a click boundary, and
`--keep-going` walks past the first difference instead of stopping. `--game <swf>` and `--dir <home>`
move the duel to another title and another run home — both default to leo56 and `debug-tmp/leo56` —
so a duel with `i-pong2` or a rabbit title writes `debug-tmp/duel-audit/<title>/` instead; reports
land as `duel-<tag>.probe.txt` beside both worker logs inside that home.

`debug-tmp/duel-audit/` is that leg's home (`DUEL-AUDIT.md` records its commands and findings) and
carries its own `bash.py`, which reads the `bash.txt` sitting beside it. The copy taken from
`debug-tmp/leo56/` searched upward for `debug-tmp/leo56/bash.txt`, so batches written for the new
folder never ran and the previous leo56 batch was replayed as duplicated output instead.

Two comparison traps proved on leo56 (2026-11-22): a `shot` step writes a PNG only for the native
runner — the reference worker renders nothing headless and answers `frames":"metadata-only"`, so its
log says `SKIP(headless)` — and poll keys are **literal**, not pattern-matched. The reference walks
the stage root as `_root` and appends each placement's own name, while the native side flattens an
unnamed container: leo56's root places the game inside an auto-named instance, so the reference
reports `avm1.clip._root.instance3.a.currentFrame` where the native worker reports
`avm1.clip._root.a.currentFrame`. Read both logs' `[dump …]` key sets before assuming a shared key.

Older single-engine drivers, kept as history rather than a route: `debug-tmp/leo56/fast-nav-probe.py`
and the `gen-puzzle*-probe.py` family (the authored click route, still incomplete — `fast-nav-probe.py`
was only its beginning), `debug-tmp/audit-leo-worker.py` (the deprecated desktop worker),
`debug-tmp/ipong/*.py`, `debug-tmp/rabbit_*.py`, `tests/worker_protocol.sh` (protocol contract
assertions).

## 6. Trace switches (opt-in, in the same binaries)

`NSR_LOG_LEVEL=debug` lowers the logger floor; the worker and `--debug-frames`/`--benchmark` modes
route scoped records to stderr. Scopes worth grepping: `avm1.display`, `avm1.timeline`,
`session.timeline`, `movie.timeline`, `movie.text`, `movie.shape`, `movie.morph`, `movie.button`,
`worker.timing`, `worker.protocol`, `worker.frames`, `avm1.target`. With `NSR_TRACE_INPUT`, the GUI
trace also logs `worker.protocol` tick/render dispatch and frame-reply parsing plus `worker.frames`
canvas presentations; that separates a stopped playhead from a stalled GUI frame path.

Switches: `NSR_TRACE_INPUT`, `NSR_TRACE_BUTTON_SCAN`, `NSR_PROBE_BUTTON_GRID`,
`NSR_RECORD_INPUT` (append one JSON line per input event with the monotonic simulation frame, matching Ruffle's `RUFFLE_TRACE_INPUT_LOG` frame),
`NSR_REPLAY_INPUT` (re-fire a recorded route at its recorded ticks; the worker
`replay` command loads the same file on demand),
`NSR_TRACE_TIMELINE`, `NSR_TRACE_TIMELINE_LEO`, `NSR_TRACE_TIMELINE_RABBIT`,
`NSR_TRACE_TIMELINE_MRS`, `NSR_TRACE_TIMELINE_TIMER`, `NSR_TRACE_TIMELINE_PLAYER`,
`NSR_TRACE_TIMELINE_INSTANCE`, `NSR_TRACE_AVM1_DISPLAY`, `NSR_TRACE_TEXT`, `NSR_TRACE_SHAPE`,
`NSR_TRACE_MORPH`, `NSR_TRACE_MORPH`/`NSR_TRACE_AVM1_TIMELINE_SCRIPTS`, `NSR_TRACE_WORKER_TIMING`,
`NSR_PROFILE_FRAMES`, `NSR_DEBUG_LABEL`. Some of these are compiled with hard-coded character-ID
filters (the timeline ones are, e.g. id 90/234/408/359 for Leo, 183/117 for the rabbit); the
filters are trace aids, not behavior, and are worth pruning later.

## 7. Reference material and checkouts

- `../RuffleTrace` is the local instrumented Ruffle checkout (ruffle_core 0.7.1, pinned base
  `99182b51`). `TRACE-README.md` documents the opt-in AVM1/AVM2 interpreter trace and the headless
  `avm2_trace_runner` example. Its **desktop** worker (`target/debug/ruffle_desktop --no-gui …`) is
  **deprecated** in favour of headless debug runs with screenshots: it opens an X window, needs a
  human to interact and pause it, and its logs are only readable afterwards
  (`debug-tmp/audit-leo-worker.py`, `debug-tmp/audit-leo-ruffle/worker.log` archive that session).
  The desktop player (`target/debug/ruffle_desktop <movie.swf>`, needs a real display)
  carries an opt-in input recorder: `RUFFLE_TRACE_INPUT_LOG=<path>` appends one JSON
  line per event stamped with the Player's monotonic `frames_advanced_total` (a
  `run_frame()` counter — not `current_frame()`, which a stopped/looping root parks);
  tick-based, so a laggy PC cannot desync a route. `debug-tmp/leo56/record_to_probe.py` converts a recording from
  either engine into a probe-route draft. The reference side of the shared probe is the headless core example
  `core/examples/avm1_debug_worker.rs`, which speaks the native worker's JSON-line protocol —
  `negotiate` answers `metadata-only`, `debug-state` answers `avm1.clip.<instance path>.currentFrame`
  scalars walked from the stage root, `trace` opens/closes the opcode and display gates — and is run
  from the repo root as `probe_runner.py --runner ruffle`. `core/examples/avm1_route_runner.rs` is the
  older route feeder that printed opcode/display windows without `debug-state`.
- The user has installed the latest rustup and rustc, to build the example simple cd to the ruffle directory and build:

  ```bash
  cd ../RuffleTrace && cargo build --offline -j 10 --package ruffle_core --example avm1_debug_worker
  ```

  Swap the `--example` name for `avm1_route_runner` to rebuild the older route feeder. The binary
  lands at `target/debug/examples/avm1_debug_worker` — the `examples/` segment is required,
  `target/debug/avm1_debug_worker` does not exist.
  Ruffle opcode tracing inflates tick cost (80–95 ms), so never compare timing against a traced
  Ruffle run. The matching opt-in gates are `RUFFLE_TRACE_TIMING=1` (one-second
  `[ruffle.timing]` windows with `tick_avg_ms`/`tick_max_ms`) and
  `RUFFLE_PROFILE_AVM1_OPCODE_COSTS=1` (`0xnn:us/count` costs); use timing and cost runs
  separately, and compare them with NSR's `NSR_TRACE_WORKER_TIMING`, `NSR_PROFILE_FRAMES`
  and `NSR_PROFILE_AVM1_OPCODE_COSTS` gates. The worker now runs frame 1 once before `READY`
  (one exact frame duration via `player.frame_rate()`): autoplay only sets the run state, so an
  unprimed worker ran frame 1 on the
  FIRST tick and trailed every nsr playhead by one frame (the uniform +1 confound); with the prime
  both sides share one tick-to-frame mapping (cf9n ladder: MATCH at every step).
- Widen the debug scalar surface first in NSR and then always make sure to match it in Ruffle.
- All .rs files use standard Rust. Treat invalid syntax as a generation or tool-output error unless
  repository evidence demonstrates otherwise.
- Commit any changes to RuffleTrace (it is our fork)
- Useful comparison points for SWF semantics: `core/src/display_object/movie_clip.rs`
  (`run_goto`, `survives_rewind`, `queue_remove_object`, `place_object`, `remove_object`),
  `core/src/display_object.rs`, `core/src/avm1/globals/movie_clip.rs`, and the swf tag reader.
  Read them for semantics only; do not copy their code.
- Adobe's SWF file format reference and the AVM1/AVM2 (ActionScript 1–3 / ABC) opcode references are
  the specification source; the repo's ledgers in `docs/SWF_TAG_AUDIT.md` and
  `docs/avm1-action-catalog.json` already map tag codes and opcode shapes to versions.

## 8. Engine decisions to preserve

- **Qt is a deliberate choice, not a convenience.** It supplies both audio playback and the
  windowing/widget layer; SDL has no widget layer and ImGui has no audio, so neither replaces it.
  Do not swap the GUI stack to chase a rendering bug.
- SWF-version capability tables are **layered**: the SWF 1 profile is loaded, then SWF 2 is merged
  over it, then SWF 3, and so on, instead of scattering `if (swfVersion …)` checks. That is what
  raised playback to 2× and is the shape to keep when adding versions.
- Native AVM1 compilation is commented out (LLVM is still required to build `src/native.cpp`), and
  there is **no hardware rendering path yet** — rasterization plus PNG encoding is synchronous in
  the worker and is the current display-FPS limit. Renderer selection (software/Vulkan/OpenGL)
  must stay independent from SWF semantics.

## 9. Known container gaps

- X/window capture tools (`xdotool`, `import`, `ffmpeg -x11grab`) used by the Ruffle interactive
  workflow are **not confirmed present** in the container; verify before attempting a window capture,
  and prefer the headless worker protocol for screenshots.
- No `gdb`/`valgrind` confirmed; sanitizer work uses the host's `build-sanitize/` tree instead.
- `git` works (`/usr/bin/git`, installed via apt) and the `origin` remote is
  `https://github.com/Akadine/NativeSwfRunner.git`; pushing needs interactive GitHub auth, so land
  focused commits locally and push when auth is available.
  
## 10. Temporary files

- Each project directory should have it's own debug-tmp
- When possible, prefer to use the project's own debug-tmp when working on that project instead of using the system tmp folder.
- When an item in a project/debug-tmp/subfolder that you are working in is superceded or depreciated remove it. For runs of a probe (i.e debug-tmp/leo56/probe_run_xx/) only keep the last 2-5 relavant runs.

## 11. Fixtures

- Fixtures should be made in the MINIMUM swfVersion needed to test that opcode, by which version SWF we are on. 
- Currently we are working on SWFv3 titles, so the fixtures made should be SWFv3.
- When we move on to SWFv4, then the fixtures will be SWFv4 as well.

## 12. Python Tools

Scan the entire repo for existing python tools. Prefer to use/extend an existing tool before handrolling a new one.

## 13. External Agent: verified invocation (codex-cli 0.172.0, verified 2026-12-02)

The working command form, run from the repository whose sources the agent should read so that relative paths resolve:

```bash
cd <repo-being-researched>
# the request lives in an ignored file so shell quoting cannot break it
codex --no-daemon exec --skip-git-repo-check \
  --sandbox workspace-write \
  "$(cat debug-tmp/codex-prompt-<topic>.txt)" \
  > debug-tmp/<topic>.out 2> debug-tmp/<topic>.err
```

--OR--

```bash
debug-tmp/PythonTools/CodexMiniHarness/codexloop.py --prompt prompt_file.txt --sentinel "STRING TO EMIT WHEN TASK COMPLETE" --verify "file_to_verify_completion.py --OR-- python3 command to verify completion (either must exit 0 for completion)" --rounds 3 --out debug-tmp/<folder-to-output-to> > debug-tmp/file_name.out 2> debug-tmp/codex-loop.err & echo started $!
```
read debug-tmp/PythonTools/CodexMiniHarness/codexloop.md for more info. The loop takes three markers:
the completion --sentinel (its own whole line, and --verify must exit 0 too), --blocked (default
BLOCKED:, stops the loop with exit 2), and --more-work (default NEEDS MORE WORK, the middle state:
real progress but the goal clause not met yet, which keeps the loop running and grants one extra
round per request up to --extra-rounds beyond --rounds). Put the marker contract you want into the prompt itself, and pass the same phrases to the loop.
One codex run is cut off after `--codex-timeout` seconds (default 900) and recorded as exit 124 with an empty report, which counts against the round budget; raise it for rounds that rebuild the reference worker.
For an engine rung (fixture first, then the engine, then the full sweep) budget more rounds up front: --rounds 4 --extra-rounds 5 is enough for the fixture-plus-engine rungs recorded so far, while --rounds 1-2 only ever reaches the fixture step and stops at NEEDS MORE WORK.

Verified behavior of that command:

- `stdout` carries ONLY the final message; `stderr` carries the read/reasoning transcript and the
  `tokens used` count. Redirect both to files under `debug-tmp/`, never to the system temp folder,
- Codex is really fast. If the request is unusually large you may want background the process so it does not take the single agent thread.
- Codex should be ALWAYS doing something in the background for you; if Codex is not running you are not micromanaging resources effectively.
- Put the request in a file and pass it as the single argument `"$(cat <file>)"`. Composing the request inline with `printf` and parentheses fails in bash (`syntax error near unexpected token '('`, exit 127) and silently launches nothing.
- One request does a whole-file job.
- Make sure to give it NON-COMPETING work.
- `codexloop.py` takes a steering note from `debug-tmp/PythonTools/CodexMiniHarness/codex-steer.txt`, which must contain exactly `NONE` while the loop is left alone. If the file holds anything else, the loop folds it into the NEXT round's request verbatim and resets the file to `NONE`, so it applies once. Write your answer to a question the running loop asked (its last report line) into that file between rounds; the running round does not see it, and a loop started after the edit picks it up from its first round onward.
- Use codexloop.py to coax it to complete the full tasklist and not just the first part of the list. A 20 part list with out the loop produced only the 6 easiest items on the list, the next request dropped the 14 remaining to 7. A following request using codexloop.py ran 7 loops autonomously and produced the remaining 7 large items complete and in working order.
- DO NOT use nohup (detached), it blocks you from seeing when codex finishes. Give it a very large respectable timeout, like 18 or 20 minutes.
