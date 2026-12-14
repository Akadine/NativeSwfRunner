# NativeSwfRunner fork instructions

## Scope

This fork is for a behavior-preserving refactor of `Session::executeActionRecords` in
`src/session_avm1_actions.cpp`. First split its operation groups into named functions and make the
master dispatcher call those groups in the existing order. After that, move and subdivide one group
at a time. Keep behavior unchanged throughout this refactor.

Do not edit `src/session_playhead.cpp` or attempt to remove any of the 13 known fixture failures.
They were added while tracking down the `first_div=48` issue and remained unresolved at the refactor
fork. Preserve the clean starting point at commit `74f9aa8` and the baseline red set recorded in
`TODO.txt`.

## Environment and commands

Codex command execution starts on the Fedora host. Source edits, Git operations, and Python tools
run directly from the host. CMake configuration, compilation, and C++ runtime tests must run inside
the Ubuntu `strata-box`; prefix those commands with `distrobox enter strata-box --`.

The fork worktree is `/var/home/Spidey1980/GithubProjects/NativeSwfRunner-refactor`. Build and run
the C++ runtime tests with:

```bash
distrobox enter strata-box -- bash -lc '
  cd /var/home/Spidey1980/GithubProjects/NativeSwfRunner-refactor &&
  export TMPDIR="$PWD/debug-tmp" &&
  mkdir -p debug-tmp/cmake-stubs/lib &&
  ln -sfn /usr/lib/x86_64-linux-gnu/libLLVM.so.22.1 debug-tmp/cmake-stubs/lib/libLLVM.so &&
  cmake -S . -B build-container -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Debug \
    -DLLVM_DIR=/usr/lib/llvm-22/cmake \
    -DCMAKE_CXX_FLAGS="-L$(pwd)/debug-tmp/cmake-stubs/lib" &&
  make -C build-container native-swf-runner runtime-tests -j6 &&
  QT_QPA_PLATFORM=offscreen ./build-container/runtime-tests tests/fixtures
'
```

Fixture generation and assertion emission run directly from the host when fixture definitions need
changes. Assertion JSON is pinned to the reference; do not regenerate it during a behavior-preserving
refactor loop.

```bash
python3 tests/make_fixtures.py
python3 tests/emit_assertions.py
```

Run the NSR fixture sweep inside `strata-box`:

```bash
distrobox enter strata-box -- bash -lc '
  cd /var/home/Spidey1980/GithubProjects/NativeSwfRunner-refactor &&
  export TMPDIR="$PWD/debug-tmp" &&
  python3 tests/fixture_tests.py --runner nsr
'
```

`fixture_tests.py` creates its ignored reference worker config under this checkout's
`debug-tmp/json/worker.json` when it is absent.

## Refactor gates

- Before changing code, record the current measurement. The clean baseline is 2,173 passing
  `runtime-tests` assertions and 13 `fixture_tests.py --runner nsr` failures.
- After each refactor change, build in `strata-box`, run `runtime-tests`, then run
  `python3 tests/fixture_tests.py --runner nsr` inside the box. Keep the same 13 baseline failures
  and add no new ones. Ruffle and assertion emission are not needed for these unchanged,
  reference-pinned fixtures. Do not attempt to reduce the red set.
- Commit each working refactor step and provide a brief loop summary with the commit, changed group,
  build result, runtime assertion count, and fixture red count.
- Group helpers must preserve action ordering, stack/register/constant-pool state, target context,
  branch behavior, return handling, and failure behavior. Avoid behavior changes disguised as
  cleanup.

## Project structure and implementation rules

- Keep extracted AVM1 action groups in `src/session_avm1_actions_helpers.cpp` and declare them in
  its companion header; keep dispatch order in `src/session_avm1_actions.cpp`.
- `src/` contains the Qt runner, session runtime, AVM1/AVM2 interpreters, SWF parser, display surface,
  logging, worker protocol, and artifact handling.
- `lib/flashlite/` is portable SWF parsing code and must not depend on Qt or runner logging.
- `tests/` contains generated SWF fixtures and C++/Python verification tools. Generate fixtures with
  `tests/make_fixtures.py` and emit assertion JSON with `tests/emit_assertions.py` only when their
  definitions need updating.
- Use C++20, four-space indentation, braces on the same line, and descriptive names. Keep helpers
  focused and preserve scoped logger diagnostics.
- Use `debug-tmp/` for local logs and scratch data. Keep SWF GAMES, archives, generated local game
  data, and compiled outputs untracked.
- Do not enable network requests or navigation from SWF runtime code. Keep local asset loads confined
  to the movie's asset root.
