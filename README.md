# Native SWF Runner

A C++ desktop runner and an incremental, Lightspark-derived SWF library called **FlashLite**. This is an early development build, not a general-purpose Flash replacement. **Bubble Tanks currently reaches smoke-test checkpoints but is not fully playable yet.** Most interactive Flash games still need broader runtime coverage.

## Run on this machine

```bash
cd ~/GithubProjects/NativeSwfRunner
./run.sh
# Or start the original demonstration movie:
./run.sh tests/fixtures/native-demo.swf
# Force AVM2 methods through the interpreter without native compilation:
./run.sh -nocompile tests/fixtures/native-demo.swf
```

`run.sh` uses the existing `fedora` Distrobox container, where the dependencies are installed. Paths supplied to the runner may be absolute. The game files under `/run/media/Spidey1980/Data/Games` are read without modification.

The optional `SWF GAMES/` directory is a local library and is ignored by Git. Add only SWFs you have permission to use; the project does not redistribute downloaded game files.

Use **File → Open SWF**, or drag a local SWF onto the window. Supported movies start automatically. Space pauses/resumes; N steps a frame; Ctrl+R restarts. Double-click an asset to inspect a shape/bitmap/sprite or preview an MP3 sound. Unsupported games remain paused; **Run → Preview timeline without scripts** is explicitly a preview, not gameplay.

**Options → Render resolution** sets the internal render image independently of the window size. **Options → Speed** controls timeline advancement. **Help** contains a tutorial and About information.

## Compilation and save states

The runner records a source-hash/ABI-validated compilation manifest between runs, including the serialized ABC method bytecode plan and compiler diagnostics. The live worker still uses the in-memory JIT path while reloadable native code is developed. At startup it reopens the original SWF and loads images, sounds, and other resources from that source file.

Compiled artifacts are local cache files and are ignored by Git. They must not be uploaded with the source project or treated as redistributable game assets.

F5 saves state and F8 restores it while the movie is paused. States contain the source path and SHA-256, timeline tick, fractional frame time, speed, resolution, pause state, pause reason, queued input, timers, pending events, deterministic random state, AVM2 heap/display snapshots, retained event targets, and active sound-channel metadata. Unsupported movies can save a `timeline` state while paused, but cannot restore ActionScript gameplay objects. States do not contain compiled code.

Runtime state is available only for features the current interpreter can represent; unsupported methods remain logged and may leave a movie paused. Preview mode is an asset/timeline inspection mode and does not save gameplay state.

## Implemented

- Standalone `libflashlite.so`: FWS, CWS, and ZWS decompression, bounded SWF container/tag parsing, and lossless palette/RGB15/ARGB bitmap decoding. Its only direct external dependencies are zlib and liblzma; it does not depend on Qt, LLVM, or Lightspark's engine.
- Qt desktop shell with File, Run, States, Options, Help, diagnostics, and an asset browser. The
  shell presents frames through `DisplaySurface` (`src/display.h` / `src/display.cpp`); a future
  nested canvas or terminal backend can replace the Qt surface without changing SWF loading,
  compilation, or session state.
- SWF folder discovery is isolated in the reusable `SwfLibrary` class (`src/library.h` /
  `src/library.cpp`) so other front ends can reuse the same local library behavior.
- The AVM2 foundation is split into reusable `AvmValue`, `AvmObject`, and `Avm2Interpreter`
  types (`src/avm2.h` / `src/avm2.cpp`). Numeric methods may still use the LLVM or numeric
  fallback paths while general ActionScript support is expanded through this interpreter.
- ABC parsing preserves optional defaults, parameter names, class inheritance, instance/class
  initializers, and separate trait tables so obfuscated and metadata-heavy SWFs retain the
  information needed by the runtime.
- Runtime components use the portable scoped logger (`src/logger.h` / `src/logger.cpp`). The Qt
  shell routes records to the diagnostics dock and status bar; **Options → Write log file…**
  enables an optional file sink. The FlashLite library remains independent of this logger.
- Vector shape definitions 1–4, solid/gradient fills, basic strokes, JPEG/PNG/GIF bitmap tags, JPEG alpha, lossless bitmap tags, nested sprites, basic placement/removal, and alpha transforms.
- Sound definition extraction, local asset lookup, playback scheduling, looping, completion callbacks, channel position, transforms, concurrent runtime channels, SWF ADPCM-to-WAV decoding, and launcher MP3/PCM preview mixing. Nellymoser/Speex payloads are handed to platform backends with explicit codec names and extensions.
- ABC structural parsing and a small native compiler for straight-line numeric methods, stack/local operations, constants, and arithmetic. Unsupported bytecode is rejected explicitly; it is never silently treated as a no-op or run through another player's interpreter.
- AVM2 rejection coverage grouped by opcode and owning class is shown in the diagnostics pane and `--inspect` output. The interpreter handles AVM2 `lookupswitch` tables with variable-length case counts and bounded execution.
- Bounds/resource checks, unsupported-feature reporting, and regression tests.

## Remaining compatibility work

The remaining compatibility work is concentrated in broader SWF coverage, Bubble Tanks gameplay verification, and a larger generated/open-SWF corpus. There is no demonstrated speed advantage over Ruffle yet.

Bubble Tanks inspection: SWF 10, 650×550, 50 FPS, 883 decoded shapes, 34 bitmaps, 622 sprite definitions, 22 sounds, and 4,416 ABC methods. The current compiler accepts 26 of those methods and interprets the remaining 4,390 through the AVM2 fallback, with no rejected methods. Opcode 0x10 signed jumps and common property operations now use the fallback; collision semantics, stage progression, and full gameplay remain under investigation. Runtime tests cover launcher-facing collision safety, stage-clock progression, progress save/restore, and startup listener/input delivery.

## Build and test

On a system with C++20, CMake, Ninja, Qt6 Widgets/Multimedia, LLVM (tested with 22), zlib, and liblzma development packages:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

On this machine prefix those commands with `distrobox enter fedora --`.

### Podman runtime-directory workaround

On this Bazzite/Atomic setup, Podman may report `Failed to obtain podman
configuration: set sticky bit on /run/user/1000/libpod`. Check the host runtime
mount and directory modes before repairing them:

```bash
findmnt -no TARGET,SOURCE,FSTYPE,OPTIONS /run/user/1000
stat -c '%A %a %U:%G %n' /run/user/1000 /run/user/1000/libpod
```

The verified host state is a read-write `tmpfs` mount for `/run/user/1000`,
`/run/user/1000` at mode `700`, and `/run/user/1000/libpod` at mode `1700`, both
owned by the user. Mode `1700` appears as `drwx-----T`; the uppercase `T` is
expected because the sticky bit is set while others-execute is unset. If these
values are correct and Podman still fails, save the error and these diagnostics
while the failure is happening. Do not add a permanent mount override: the
systemd-managed per-user runtime directory is temporary, and the `rw` mount
option is already the expected state.

If `findmnt` reports `ro`, run the host remount followed immediately by Fedora
work as one command sequence. This sequence has worked without another
authorization prompt, and the remount can revert with the user session:

```bash
sudo mount -o remount,rw /run/user/1000 && distrobox enter fedora --no-tty -- bash -lc 'cd /var/home/Spidey1980/GithubProjects/NativeSwfRunner && ninja -C build'
```

If the mount later flips back to `ro`, the user-local watcher attempts a
read-write remount immediately and every tenth of a second, without printing output.
Start it in a separate host Konsole and leave that terminal open while working:

```bash
sudo /var/home/Spidey1980/.local/bin/podman-runtime-rw-watch.sh
```

The watcher runs silently until stopped. Press `Ctrl+C` in that Konsole to stop
it.

If the mount is already `rw` but `libpod` is missing or not mode `1700`, repair
the directory on the host with `sudo mkdir -p /run/user/1000/libpod` followed by
`sudo chmod 1700 /run/user/1000/libpod`. Host mount and permission commands
cannot be replaced with unprivileged commands inside Fedora.

For just the lightweight library, without Qt or LLVM:

```bash
cmake -S . -B build-format -G Ninja -DNSR_BUILD_RUNNER=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build-format
ctest --test-dir build-format --output-on-failure
```

To use it in another CMake project, add `lib/flashlite` with `add_subdirectory` after finding ZLIB and LibLZMA, then link `flashlite` and include `<flashlite/swf.h>`.

Headless inspection:

```bash
QT_QPA_PLATFORM=offscreen ./build/native-swf-runner --inspect /path/to/game.swf
```

To render one library character at a nested timeline tick, pass an output PNG,
character ID, and optional tick:

```bash
QT_QPA_PLATFORM=offscreen ./build/native-swf-runner --inspect /path/to/game.swf \
  debug-tmp/character.png 448 81
```

Normal launches open the runner window. For deterministic diagnostics, use the
debug frame mode to advance exactly a bounded number of 50 FPS frames and then
exit:

```bash
QT_QPA_PLATFORM=offscreen ./build/native-swf-runner --debug-frames 300 \
  "SWF GAMES/Bubble Tanks/bubble-tanks-tower-d-13734.swf"
```

`--benchmark path [frames]` remains available as an alias with a default of
120 frames. It reports elapsed `advance()` and render time separately, plus
simulation ticks, validated AVM1 action-record dispatches, and interpreted ABC
opcode dispatches (including nested SWF runtimes). The counters add a small
conditional per executed action/opcode in benchmark mode and remain disabled in
ordinary playback; native-compiled method instructions are not counted. Compare
only benchmark runs with the same instrumentation and compile settings. Movie
loading and initial nested-timeline setup occur before benchmark counters start.

The worker protocol also accepts `{"command":"debug-state"}`. It returns a
bounded digest plus scalar global/display-target properties, which is useful for
comparing obfuscated game state around a controlled input sequence.

Set `NSR_PROFILE_FRAMES=1` to add scoped timing records for live `Session::advance`
calls while investigating a slow movie. The setting is opt-in and does not add
timing work to normal runs.

For a focused startup diagnostic, `NSR_STARTUP_METHOD_CAP=4096` raises the
normal 256-method AVM2 startup probe cap within a bounded maximum. Leave it
unset for normal archive scans.

Regenerate the original SWF fixtures using `python3 tests/make_fixtures.py`. Tests include truncated input at every byte boundary, compression equivalence, bitmap row alignment/alpha, malformed palettes, native execution/rejection, static and nested rendering, nested frame actions, independent child animation, speed/pause, state round trips, fresh compilation on restore, and hash mismatch rejection.

See [source provenance](docs/PROVENANCE.md) and [compatibility plan](docs/COMPATIBILITY.md).
For an external local game archive, use the bounded [archive scan](docs/ARCHIVE_SCAN.md).
