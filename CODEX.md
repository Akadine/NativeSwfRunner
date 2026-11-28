# Repository Guidelines

## Project Structure

- `src/` contains the Qt launcher, `Session` runtime, AVM1/AVM2 implementation, SWF parser, display surface, logging, worker protocol, and artifact handling.
- `lib/flashlite/` is the portable SWF library; keep it independent of Qt and the runner logger.
- `tests/` contains C++ runtime/format tests and `tests/fixtures/` contains generated SWF fixtures.
- `tools/` contains corpus scanners and development utilities; `docs/` records compatibility and provenance details.
- `SWF GAMES/`, `SWFs/`, downloaded archives, compiled artifacts, and generated local game data are user-owned and must remain untracked.

## Build, Test, and Run

Use the Fedora Distrobox on this machine:

```bash
distrobox enter fedora --no-tty -- bash -lc 'cd /var/home/Spidey1980/GithubProjects/NativeSwfRunner && ninja -C build'
QT_QPA_PLATFORM=offscreen ctest --test-dir build --output-on-failure
./run.sh tests/fixtures/native-demo.swf
QT_QPA_PLATFORM=offscreen ./build/native-swf-runner --inspect path/to/movie.swf
```

If Podman reports a sticky-bit error for `/run/user/1000/libpod`, follow the
host workaround in `READ_ME_FOR_CODEX.md`: run the read-write remount, then enter Fedora
and do the work in the same command sequence. This sequence has worked without
another authorization prompt. Run it immediately because the host runtime mount
may revert quickly.

Regenerate test fixtures with `python3 tests/make_fixtures.py`. Use bounded `--debug-frames` or `--benchmark` runs for deterministic SWF diagnostics. Run focused tests after changes, then the full CTest suite.

## Shell-Based File Edits

- For repository text edits, use the shell-based Python read/replace/write procedure when the patch editor requests extra approval. Verify the expected match count before writing, then review the result with `git diff --check` and `git diff`. Keep edits inside the workspace; filesystem boundaries and required approvals still apply.

## Coding Style

-Use C++20, four-space indentation, braces on the same line, and descriptive `camelCase` functions with `PascalCase` types. Keep reusable behavior in focused classes and headers; prefer existing scoped `Logger` records over `std::cout`/`std::cerr` probes. Bound recursion, input queues, method execution, and corpus scans. Do not add Qt dependencies to FlashLite.
-If python is needed in the same project, follow the same guidlines as for C++20.

## Commentary Guidelines

-Use full docstring style (JSDoc) comments so methods can be inspected in IDEs by the comments. If the language does not allow for it just use JSDoc guidelines.
-Use minimal comment in method bodies for code that comments itself (easy stuff), be more descriptive for tricky stuff.

## Testing Guidelines

Add a generated positive or negative SWF fixture for each parser/runtime behavior change and assert the observable result in `tests/runtime_tests.cpp`. Cover malformed-input recovery and deterministic limits. Preserve logger-based diagnostics when a behavior cannot yet execute fully.

## Commits and Pull Requests

Use short imperative commit subjects, for example `Refresh delayed timeline display bindings`. Keep commits focused and do not stage proprietary SWFs or generated artifacts. Pull requests should describe behavior changes, affected runtime areas, validation commands and results, compatibility limitations, and any archive or fixture impact.

Make a commit after every change and working fixture addition.

## Repository Safety

SWFs may be copyrighted user-provided material. Never redistribute them or local compiled code. Keep source-hash validation and offline network behavior intact. Runtime AVM1/AVM2 network requests and browser navigation must remain disabled; external score registration and similar actions are inert offline. Local AVM1 level loads and AVM2 assets must stay confined to the movie's asset root. Any change to these boundaries requires explicit design documentation and tests.

Store project debug logs, screenshots, scans, and other temporary diagnostics under `debug-tmp/`; its contents are ignored except for the tracked `.gitkeep`. Clear its contents when the artifacts are no longer needed, preserving `.gitkeep`. Do not use or clean unrelated system-managed temporary directories.

## Resources

Without copying code form any 3rd party, you are to use external resources such as Lightspark, Ruffle, and JPEXs (among others) to compare implementation details and to figure out undocumented parts of AVM/ABC. Be aware that those resources may actually contain bugs.

### JPEXS asset inspection

- For a visual/runtime mismatch, inspect the SWF as a container with JPEXS Free Flash Decompiler (FFDec): review its frame/timeline hierarchy, sprites, scripts, and media assets, then compare relevant character IDs and placements with NativeSwfRunner's logs.
- Export assets and decompiled views into `debug-tmp/<swf-stem>/jpexs-export/`. Keep modified SWF copies used for asset swaps in that same ignored per-movie directory; never overwrite the user's source SWF or check extracted media into the repository.
- Record the source SWF hash, FFDec version/commit, export or swap performed, and corresponding runtime observation in a short note under `debug-tmp/<swf-stem>/` so the result can be reproduced. Treat FFDec's display/decompilation as another reference to test, not as ground truth.
- When FFDec is unavailable, note that in the debug record and continue with the other inspection paths; don't silently substitute unverified export results.

#### Development Instructions
------------------------
1) Continue with Next Step in TODO.txt.
2) Keep changes dry and split reusable behavior into focused classes/functions.
3) Add or update fixtures and tests for each implementation change.
4) Check the FULL SWF GAMES archive for improvements.
5) Update the verified baseline, archive findings, runtime work, test work, and Next Step.
6) Check Ruffle source if you run into issues to gain knowledge on nuances. DO NOT COPY Ruffle code. For example: we had declocal take an operand, when it is operandless.
7) If the project is complete with nothing left, emit exactly: NativeSwfRunner is complete, nothing left to do.
8) Update TODO including Next Step.
9) Return to step 1.
