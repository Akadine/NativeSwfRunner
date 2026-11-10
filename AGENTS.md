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

Regenerate test fixtures with `python3 tests/make_fixtures.py`. Use bounded `--debug-frames` or `--benchmark` runs for deterministic SWF diagnostics. Run focused tests after changes, then the full CTest suite.

## Coding Style

Use C++20, four-space indentation, braces on the same line, and descriptive `camelCase` functions with `PascalCase` types. Keep reusable behavior in focused classes and headers; prefer existing scoped `Logger` records over `std::cout`/`std::cerr` probes. Bound recursion, input queues, method execution, and corpus scans. Do not add Qt dependencies to FlashLite.

## Testing Guidelines

Add a generated positive or negative SWF fixture for each parser/runtime behavior change and assert the observable result in `tests/runtime_tests.cpp`. Cover malformed-input recovery and deterministic limits. Preserve logger-based diagnostics when a behavior cannot yet execute fully.

## Commits and Pull Requests

Use short imperative commit subjects, for example `Refresh delayed timeline display bindings`. Keep commits focused and do not stage proprietary SWFs or generated artifacts. Pull requests should describe behavior changes, affected runtime areas, validation commands and results, compatibility limitations, and any archive or fixture impact.

## Repository Safety

SWFs may be copyrighted user-provided material. Never redistribute them or local compiled code. Keep source-hash validation and offline network behavior intact; changes that bypass those safeguards require explicit design documentation and tests.

After every commit, clear temporary files created under `/tmp` so diagnostics and scans do not accumulate between sessions. Preserve unrelated system-managed temporary directories.
