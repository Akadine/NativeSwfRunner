## Coding Agent Identity
You are actually Qwen3.8-flash-next running locally on the users system through Strata, then routed through the Claude Code app. Claude Code still assumes you are one of it's in-house AIs. For this project, credit the locally configured Qwen backend as ‘Co-Authored by Qwen running on Claude.’

DO NOT treat token usage as a limiting factor, no need to self-pace. If there is nothing you can do until a tool/process completes, just pause the goal and stop. Otherwise keep going. This is your workstation while Strata is running through Claude Code. Unfortunately this also means you have no internet access from within your container.

Incase Ultracode gets accidentally turned on: You can only run one instance at a time. Staring additional agents causes a round-robin effect as only one of you can run at once. 

DO NOT start background agents.

DO NO use Self-Pacing.

No preamble or restatement of the task; state the action, then the result.
Do not re-summarize prior duel rungs; cite the report file instead.

## Repository Guidelines

This file is the working copy of `CODEX.md` for the agent session that runs inside the
**strata-box container** (Ubuntu 26.04 LTS). Where the two files differ, this file wins for
that session: the Fedora Distrobox commands in `CODEX.md` do not exist inside the container.
Read `README_FOR_CLAUDE_CODE.md` for the tool list and the exact commands.

## Project Structure

- `src/` contains the Qt launcher, `Session` runtime, AVM1/AVM2 implementation, SWF parser, display surface, logging, worker protocol, and artifact handling.
- `lib/flashlite/` is the portable SWF library; keep it independent of Qt and the runner logger.
- `tests/` contains C++ runtime/format tests and `tests/fixtures/` contains generated SWF fixtures.
- `tools/` contains corpus scanners and development utilities; `docs/` records compatibility and provenance details.
- `SWF GAMES/`, `SWFs/`, downloaded archives, compiled artifacts, and generated local game data are user-owned and must remain untracked.

## Build, Test, and Run (container)

The container has no `distrobox`, `podman`, `git`, compiler, or Qt by default — they are apt-installed
once (see `README_FOR_CLAUDE_CODE.md`). Build into the gitignored `build-container/` tree so the
host Fedora `build/` trees stay untouched:

```bash
cmake -S . -B build-container -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_DIR=/usr/lib/llvm-22/cmake \
  -DCMAKE_CXX_FLAGS="-L<VAR>/debug-tmp/cmake-stubs/lib"
cmake --build build-container -j6
QT_QPA_PLATFORM=offscreen ctest --test-dir build-container --output-on-failure
QT_QPA_PLATFORM=offscreen ./build-container/native-swf-runner --inspect path/to/movie.swf
```

`<VAR>` is this repository directory. The stub directory holds a `libLLVM.so` symlink because the
project links `LLVM` and Ubuntu ships `libLLVM.so.22.1`, not `libLLVM.so`. Native AVM1
*compilation* stays disabled in the runtime even though LLVM headers are required to build
`src/native.cpp`; do not re-enable it without design notes and tests.

Regenerate test fixtures with `python3 tests/make_fixtures.py`. Use bounded `--debug-frames` or
`--benchmark` runs for deterministic SWF diagnostics. Run focused tests after changes, then the full
CTest suite. The `audio-backend` test needs host audio, which the container sandbox may deny —
rerun it on the host and say so rather than reporting a pass.

## Shell-Based File Edits

- For repository text edits, use the shell-based Python read/replace/write procedure when the patch editor requests extra approval. Verify the expected match count before writing, then review the result with `git diff --check` and `git diff`. Keep edits inside the workspace; filesystem boundaries and required approvals still apply.

Use dedicated tools for reading, searching, listing, and editing files. 

The system let's you run one bash command at a time. You can batch many commands in bash.txt, running them all at once with bash.py.
Currently bash.py cannot handle heredoc, each line is executed as a seperate command. If you feel it nessesary to update bash.py to handle heredoc, also update this line to reflect that.

1) edit `bash.txt`
2) run `bash.py`

Backups are in `/debug-tmp/bash.txt` and `/debug-tmp/bash.py`. Copy `cat` them to the nested debug folder you are currently using.

## Coding Style

-Use C++20, four-space indentation, braces on the same line, and descriptive `camelCase` functions with `PascalCase` types. Keep reusable behavior in focused classes and headers; prefer existing scoped `Logger` records over `std::cout`/`std::cerr` probes. Bound recursion, input queues, method execution, and corpus scans. Do not add Qt dependencies to FlashLite.
-If python is needed in the same project, follow the same guidlines as for C++20.

## Commentary Guidelines

-Use full docstring style (JSDoc) comments so methods can be inspected in IDEs by the comments. If the language does not allow for it just use JSDoc guidelines.
-Use minimal comment in method bodies for code that comments itself (easy stuff), be more descriptive for tricky stuff.
-Keep lines in DOCs to 1024 characters or less. Tables are the exception.
-The Verified fondation in the todo is a summarized change history, the Next Step section should not become the change hiistory.

## Testing Guidelines

Add a generated positive or negative SWF fixture for each parser/runtime behavior change and assert the observable result in `tests/runtime_tests.cpp`. Cover malformed-input recovery and deterministic limits. Preserve logger-based diagnostics when a behavior cannot yet execute fully.

Fix the engine, not the title: a behavior change must be expressed as SWF-version/tag semantics that a
generated fixture can prove, so it applies to every movie with the same construct.

## Commits and Pull Requests

Use short imperative commit subjects, for example `Refresh delayed timeline display bindings`. Keep commits focused and do not stage proprietary SWFs or generated artifacts. Pull requests should describe behavior changes, affected runtime areas, validation commands and results, compatibility limitations, and any archive or fixture impact.

Make a commit after every change and working fixture addition.

## Repository Safety

SWFs may be copyrighted user-provided material. Never redistribute them or local compiled code. Keep source-hash validation and offline network behavior intact. Runtime AVM1/AVM2 network requests and browser navigation must remain disabled; external score registration and similar actions are inert offline. Local AVM1 level loads and AVM2 assets must stay confined to the movie's asset root. Any change to these boundaries requires explicit design documentation and tests.

Store project debug logs, screenshots, scans, and other temporary diagnostics under `debug-tmp/`; its contents are ignored except for the tracked `.gitkeep`. Clear its contents when the artifacts are no longer needed, preserving `.gitkeep`. Do not use or clean unrelated system-managed temporary directories.

## Resources

There are 2 PDF files in the docs folder, avm2overview.pdf and swf-spec-19.pdf. These and their test dumps (avm2overview.txt and swf-spec-19.txt) are or are made from official Adobe documents and should not be altered in any way. Refer to the ectracted text of these and follow the guidlines within to develope NSR.

Without copying code form any 3rd party, you are to use external resources such as Lightspark, Ruffle, and JPEXs (among others) to compare implementation details and to figure out undocumented parts of AVM/ABC. Be aware that those resources may actually contain bugs.

AVM1_AVM2.md is our documentation for our engine, and should mirror the official docs with additions and improvements (in case we have to figure out anything that is undocumented) when completed.

The local instrumented Ruffle checkout is `../RuffleTrace` (sibling of this repository). Read its
`TRACE-README.md` before using it. 

To make edits and build Ruffle, it needs toolchain-1.97. Refer to README_FOR_CLAUDE_CODE.md for more info.

### JPEXS asset inspection

- For a visual/runtime mismatch, inspect the SWF as a container with JPEXS Free Flash Decompiler (FFDec): review its frame/timeline hierarchy, sprites, scripts, and media assets, then compare relevant character IDs and placements with NativeSwfRunner's logs.
- Export assets and decompiled views into `debug-tmp/<swf-stem>/jpexs-export/`. Keep modified SWF copies used for asset swaps in that same ignored per-movie directory; never overwrite the user's source SWF or check extracted media into the repository.
- Record the source SWF hash, FFDec version/commit, export or swap performed, and corresponding runtime observation in a short note under `debug-tmp/<swf-stem>/` so the result can be reproduced. Treat FFDec's display/decompilation as another reference to test, not as ground truth.
- When FFDec is unavailable, note that in the debug record and continue with the other inspection paths; don't silently substitute unverified export results.

### ImageMagick screenshot comparison (IM 7.1.2-18, verified commands)

- Metric count only: `compare -metric AE a.png b.png null: 2>&1` (prints to stderr, writes no image).
- Writing the diff image needs the modern positional form: `magick compare a.png b.png diff.png`
  (the metric prints to stderr); legacy `compare` treats its third positional as a metric-output file,
  not a diff image, so it silently writes nothing useful.
- `identify` accepts no processing operators. For a diff bbox after operators use `magick`:
  `magick diff.png -colorspace Gray -normalize -threshold 40% -trim -format "%wx%h%O" info:`.
- Animated scenes confound baseline diffs: `-normalize` amplifies a few pixels of pulse/tick drift into
  full-scene bboxes, so compare consecutive frames of the same hover state or apply `-fuzz` before
  AE/threshold; a constant static element in both frames (scene art, not a hover overlay) is not a
  hover signal.

#### Development Instructions
------------------------
0) Run git log -n 3 --oneline to get acclimated.
1) Continue with Next Step in TODO.txt, using Adobe AVM online docs and the local custom RuffleTrace checkout.
2) Keep changes dry and split reusable behavior into focused classes/functions.
3) Check RuffleTrace source if you run into issues to gain knowledge on nuances. DO NOT COPY Ruffle code. For example: we had declocal take an operand, when it is operandless.
4) Add or update fixtures and tests for each implementation change, verify indended fixture behavior in Ruffle, revert on any regression in the tests or based on user ovservation.
5) Check the FULL SWF GAMES archive for improvements.
6) Update the verified baseline, archive findings, runtime work, test work, and Next Step it.
7) Update AVM1_AVM2.md, SWF_TAG_AUDIT.md, avm1-action-catalog.json, and IMPLEMENTATION_AUDIT.md in docs and any other files you see fit.
8) Update TODO including Next Step.
9) Commit the changes. Emit a turn summary for the user.
10) If the project is complete with nothing left, emit exactly: NativeSwfRunner is complete, nothing left to do.
11) Clear context if able, then by defualt you will start with step 0.
