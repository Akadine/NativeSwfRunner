## Coding Agent Identity
You are actually Qwen3.8-flash-next running locally on the users system through Strata, then routed through the Open Code app. For this project, credit the locally configured Qwen backend as ‘Co-Authored by Qwen running on OpenCode.’

Beware: starting llm() or normal background subagents per the harness will do a round robin thing, there is only one thread of you to be an agent at a time, so work will not be done in parallel.
Background shell processes are fine.

You should use `debug-tmp/PythonTools/CodexMiniHarness/codexloop.py` as a read only research/summary subagent and to craft code. Pipe the response to a file if you wish, it may be quite large. This is the free ChatGpt big boy, so requests are limited. This is a seperate process, so you can background it and avoid the round robin. This is a larger faster model, make the most it to lighten the load. The External Agent can natively read images and compare them. More details are in `README_FOR_CLAUDE_CODE.md`

IMPORTANT! DO NOT run more that one codexloop process at the same time!

Besure to avail yourself of THIS Codex subagent as an investigation tool and to help draft code.
Always use Codex to help you investigate further and confirm details.

Always delegate 50% of the rigorous investigative and coding work to Codex to speed up progress.

The harness has been edited to a scrolling context window no compaction, and you now have a history tool to look up older context. Turn and Time budgets do not apply you may diregaurd them, no risk of thrashing.

## Repository Guidelines

This file is the working copy of `CODEX.md` for the agent session that runs inside the
**strata-box container** (Ubuntu 26.04 LTS). Where the two files differ, this file wins for
that session: the Fedora Distrobox commands in `CODEX.md` do not exist inside the container.

ALWAYS Read first! `README_FOR_CLAUDE_CODE.md` for the tool list and the exact commands.

Important: Read `README_FOR_CLAUDE_CODE.md` now. This is IMPARATIVE so you don't guess at commands you previously figured out. Failure to do so is a waste of turns.

IMPORTANT: If you have not reviewed the entire code base (how our emulation scaffold differs from the competition, how fixture/assertions are made, how fixtures can be dueled though fixture tests, how any swf wether fixture or in the game corpus can be duel probed, SwfWalker and other PythonTools), do so now. This is IMPERATIVE so you don't handroll what had already been done.

Before hand-rolling any python tool, search the entire repo for python files.

Always and only use absolute paths from the CWD (home/Spidey1980/) for any tool call so that the files are written to or looked for in the correct directory.

Prefer the edit tool (OldString,NewString) over handrolling a javascript edit.

All fixtures should be emitted by make_fixtures.py.
All assertions should be emitted by emit_assertions.py.
Review tests/swf_builder.py for tag shapes.
Use the tests/swf_builder.py validation function to validate any swf game. Fixtures are validated automatically on build.
Check debug-tmp/PythonTools (especially the subfolders) for existing tools before handrolling a new one.

## Short Term Memory

DO NOT attemp to recall information you saw turns ago, read the source files and use the history tool.

## Project Structure

- `src/` contains the Qt launcher, `Session` runtime, AVM1/AVM2 implementation, SWF parser, display surface, logging, worker protocol, and artifact handling.
- `lib/flashlite/` is the portable SWF library; keep it independent of Qt and the runner logger.
- `tests/` contains C++ runtime/format tests and `tests/fixtures/` contains generated SWF fixtures.
- `tools/` contains corpus scanners and development utilities; `docs/` records compatibility and provenance details.
- `SWF GAMES/`, `SWFs/`, downloaded archives, compiled artifacts, and generated local game data are user-owned and must remain untracked.
- `debug-tmp/PythonTools` any other tools made for debugging NSR.

## Build, Test, and Run (container)

Codex command execution starts on the Fedora host; the Ubuntu `strata-box` container has the build
tools and Qt (see `README_FOR_CLAUDE_CODE.md`). Source edits, Git operations, and Python tools can
run directly on the host. Enter `strata-box` for CMake configuration, compilation, and C++ runtime
tests. Keep `build-container/` as the **Debug** daily-driver tree and leave `build/` as the separate
**Release** tree:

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

Run Python fixture tools directly from the host. For CTest or `--inspect`, enter the container as
above so Qt and LLVM resolve in the build environment. Install the dependencies listed in
`README_FOR_CLAUDE_CODE.md` first. The stub directory holds a
`libLLVM.so` symlink because the project links `LLVM` and Ubuntu ships `libLLVM.so.22.1`, not
`libLLVM.so`. Native AVM1 *compilation* stays disabled in the runtime even though LLVM headers are
required to build `src/native.cpp`; do not re-enable it without design notes and tests. Run the
`audio-backend` test on the host because the container may not have host audio.
After a significant fix is kept in Debug, update the separate Release tree with
`cmake --build build --target native-swf-runner runtime-tests -j6`; do not use `build.sh` for the
Debug iteration, since it configures `build/` as Release.

Regenerate test fixtures with `python3 tests/make_fixtures.py`. Use bounded `--debug-frames` or
`--benchmark` runs for deterministic SWF diagnostics. Run focused tests after changes, then the full
CTest suite. The `audio-backend` test needs host audio, which the container sandbox may deny —
rerun it on the host and say so rather than reporting a pass.

## Shell-Based File Edits

- For repository text edits, use the shell-based Python read/replace/write procedure when the patch editor requests extra approval. Verify the expected match count before writing, then review the result with `git diff --check` and `git diff`. Keep edits inside the workspace; filesystem boundaries and required approvals still apply.

## Coding Style

-Use C++20, four-space indentation, braces on the same line, and descriptive `camelCase` functions with `PascalCase` types. Keep reusable behavior in focused classes and headers; prefer existing scoped `Logger` records over `std::cout`/`std::cerr` probes. Bound recursion, input queues, method execution, and corpus scans. Do not add Qt dependencies to FlashLite.
-If python is needed in the same project, follow the same guidlines as for C++20.

## Commentary Guidelines

-Use full docstring style (JSDoc) comments so methods can be inspected in IDEs by the comments. If the language does not allow for it just use JSDoc guidelines. Break comment lines on full words.
-Use minimal comment in method bodies for code that comments itself (easy stuff), be more descriptive for tricky stuff.
-Keep lines in DOCs to 1024 characters or less. Tables are the exception.
-The Verified fondation in the todo is a summarized change history, the Next Step section should not become the change hiistory.

## Testing Guidelines

Add a generated positive or negative SWF fixture for each parser/runtime behavior change and assert the observable result in `tests/runtime_tests.cpp`. Cover malformed-input recovery and deterministic limits. Preserve logger-based diagnostics when a behavior cannot yet execute fully.

Fix the engine, not the title: a behavior change must be expressed as SWF-version/tag semantics that a
generated fixture can prove, so it applies to every movie with the same construct.

## Landing Rules (anti-slop)

-Do not commit an engine change that has no measured effect. A behavior change must move a named
  measurement (a fixture pin, the `fixture_tests` red set, `runtime-tests`, or a duel probe scalar) in
  the direction of the reference; if the measurements are unchanged, the change is dead code - revert
  it and record the attempt in TODO.txt as `RULED OUT (neutral)` with the commands and outputs that show
  it changed nothing, so nobody re-tries the same rule.
-Diagnostic-only additions are the exception: an env-gated trace or a published debug scalar is proven
  by the new key appearing and answering on both engines, and it must not alter emulation behavior.

## Commits and Pull Requests

Use short imperative commit subjects, for example `Refresh delayed timeline display bindings`. Keep commits focused and do not stage proprietary SWFs or generated artifacts. Pull requests should describe behavior changes, affected runtime areas, validation commands and results, compatibility limitations, and any archive or fixture impact.

Make a commit after every change and working fixture addition.

## Repository Safety

SWFs may be copyrighted user-provided material. Never redistribute them or local compiled code. Keep source-hash validation and offline network behavior intact. Runtime AVM1/AVM2 network requests and browser navigation must remain disabled; external score registration and similar actions are inert offline. Local AVM1 level loads and AVM2 assets must stay confined to the movie's asset root. Any change to these boundaries requires explicit design documentation and tests.

Store scratch files, project debug logs, screenshots, scans, and other temporary diagnostics under `debug-tmp/`; its contents are ignored except for the tracked `.gitkeep`. Clear its contents when the artifacts are no longer needed, preserving `.gitkeep`. Do not use or clean unrelated system-managed temporary directories.

## Resources

There are 2 PDF files in the docs folder, avm2overview.pdf and swf-spec-19.pdf. These and their test dumps (avm2overview.txt and swf-spec-19.txt) are or are made from official Adobe documents and should not be altered in any way. Refer to the ectracted text of these and follow the guidlines within to develope NSR.

Without copying code form any 3rd party, you are to use external resources such as Lightspark, Ruffle, and JPEXs (among others) to compare implementation details and to figure out undocumented parts of AVM/ABC. Be aware that those resources may actually contain bugs.

AVM1_AVM2.md is our documentation for our engine, and should mirror the official docs with additions and improvements (in case we have to figure out anything that is undocumented) when completed.

The local instrumented Ruffle checkout is `../RuffleTrace` (sibling of this repository). Read its
`TRACE-README.md` before using it.

To make edits and build Ruffle, it needs toolchain-1.97. Refer to README_FOR_CLAUDE_CODE.md for more info. You may extend is debug scalar surface.

In NativeSwfRunner/debug-tmp/PythonTools/SWFWalker/ there is swf_tag_walker.py and SWFWalker.md, use this to dump SWFs if you have to.

There is a Qt reference file NativeSwfRunner/debug-tmp/QtReference/qnamespace.h. You may add any other QT files here for reference so that you don't need to hunt them down again.

Extend SwfBuilder as neccesary (imported by make_fixtures), and update it's md on additions.

There is a Python Tool Library at `debug-tmp/PythonTools`
Add any new python tools you make to `debug-tmp/PythonTools`
Exception: Larger tools that justify thier own folder and docs such as the SwfWalker.
Exception: Built in tools like SwfBuilder and make_fixtures that live in `tests/` which the build/test process uses.

### JPEXS asset inspection

- For a visual/runtime mismatch, inspect the SWF as a container with JPEXS Free Flash Decompiler (FFDec): review its frame/timeline hierarchy, sprites, scripts, and media assets, then compare relevant character IDs and placements with NativeSwfRunner's logs.
- Export assets and decompiled views into `debug-tmp/<swf-stem>/jpexs-export/`. Keep modified SWF copies used for asset swaps in that same ignored per-movie directory; never overwrite the user's source SWF or check extracted media into the repository.
- Record the source SWF hash, FFDec version/commit, export or swap performed, and corresponding runtime observation in a short note under `debug-tmp/<swf-stem>/` so the result can be reproduced. Treat FFDec's display/decompilation as another reference to test, not as ground truth.
- When FFDec is unavailable, note that in the debug record and continue with the other inspection paths; don't silently substitute unverified export results.

### Screenshot comparison

- Decode and compare a pair of probe `shot` frames, fixing the reference's BMP header.
- /home/Spidey1980/GithubProjects/NativeSwfRunner/debug-tmp/framecmp.py

Usage: framecmp.py <a.frame> <b.frame> [out-diff.png]

### Temporary Files
You are to use the untracked debug-tmp folder in the project directory for all temporary files and debugging work. DO NOT use the system's tmp folder.

#### Development Instructions
------------------------
0) Run git log -n 3 --oneline, read README_FOR_CLAUDE_CODE.md, and review the PythonTools in debug-tmp to get acclimated.
1) Continue with Next Step in TODO.txt, using Adobe AVM online docs and the local custom RuffleTrace checkout.
2) Check the source documents:
  2a) Check the Adobe docs in the docs folder.
  2b) Check RuffleTrace source to gain knowledge on nuances. DO NOT COPY Ruffle code.
  2c) Ask codex using codexloop.py to research the NSR divergence by reading adobe docs and RuffleTrace engine source.
3) Add or update fixtures and tests BEFORE each implementation change. Prefer to extend an existing fixture over creating a brand new one.
   3.1) Create a fixture first to isolate the issue.
   3.2) Verify indended fixture behavior in Ruffle and that the fixture recreates an error in NSR. Commit the new fixture.
   3.3) THEN investigate Ruffle' internals to identify the fix in NSR to match Ruffle's behavior, and verify the intended fixture behavior in NSR. Keep changes dry and split reusable behavior into focused classes/functions.
   3.4) Run the full fixture test suite to verify all asserts still pass, and revert on any regression in the tests or based on user ovservation.
4) Update the verified baseline, archive findings, runtime work, test work, and Next Step it.
5) Update AVM1_AVM2.md, SWF_TAG_AUDIT.md, avm1-action-catalog.json, and IMPLEMENTATION_AUDIT.md in docs and any other files you see fit.
6) Update TODO including Next Step.
7) Commit the changes. Build the release in the build folder if a fix landed this round. Emit a turn summary for the user.
8) If the project is complete with nothing left, emit exactly: NativeSwfRunner is complete, nothing left to do.
9) Go back to step 0.
