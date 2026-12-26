# Changes in main since the fork point `74f9aa8`

Fork point: `74f9aa8 Record the dead credit skip and the credit alternation` — also the merge-base of
the refactor fork (`/home/Spidey1980/GithubProjects/NativeSwfRunner-refactor`, branch
`refactor/avm1-action-dispatch`, 188 commits). Everything below is what main changed on its own side of
that fork, so the fork's refactor can be re-applied on top of it (or main's side re-implemented on top of
the fork) without guessing.

## Commits in main since 74f9aa8 (oldest first)

```
c14126a Record the level-pass ordering evidence and the nav-order next rung
9acaa15 Record the level self-navigation re-ask findings and the pinned-frame next rung
c8c3679 Record the re-ask alternation regression and the credited-pinned-visit rule for the next rung
2d90293 Record the charged re-ask regression and the display-list re-ask next rung
159aab0 Record the re-ask family regression and reframe the next rung to the level place-list drop
e903535 chore(session): trace loaded-level placement counts per credit visit
3f0056f Record the two neutral place-list attempts and the diagnostic next rung
c941d41 Record that no unplace path fires and reframe the rung to binding the parked frame
6bc476c Attribute the parked level's unplaces and reframe the rung to the missing bind
70f2475 Add the park-place level fixture pair probing the level entry-count off-by-one
```

## Source changes (the only two files with code, verified by `git diff --stat 74f9aa8 HEAD`)

```
 src/avm_session_playhead.cpp | 39 ++++++++++++++++++++++++++++++++++++++++
 tests/make_fixtures.py   | 48 ++++++++++++++++++++++++++++++++++++++++++++++++
 2 files changed, 87 insertions(+)
```

### 1. `src/avm_session_playhead.cpp` — env-gated placement digest (diagnostic only)

Commit `e903535` (`chore(session): trace loaded-level placement counts per credit visit`), extended by
`6bc476c` with the session id and refresh state. It is one block inserted inside the loaded-level loop of
`AvmSession::advance(double seconds)` in `src/avm_session_playhead.cpp`, immediately after the block that sets
the level object's `framesLoaded`/`_framesloaded` and immediately before the per-advance flush comment.

Anchor (end of the inserted block, keep as the re-implementation target):

```cpp
            it->levelObject->set("framesLoaded", loadedFrames);
            it->levelObject->set("_framesloaded", loadedFrames);
        }
        // Diagnostic only (NSR_TRACE_LEVEL_PLACEMENT): ...
        if (qEnvironmentVariableIsSet("NSR_TRACE_LEVEL_PLACEMENT")) {
            const auto placementDigest = [](const AvmObjectPtr &root) {
                if (!root)
                    return std::string("-");
                size_t placed = 0;
                for (size_t index = 0; index < root->childCount(); ++index) {
                    const auto child = root->childAt(index);
                    if (child && avmTruthy(child->get(QStringLiteral("__timelinePlaced"))))
                        ++placed;
                }
                return std::to_string(root->childCount()) + "/" + std::to_string(placed);
            };
            Logger::global().scoped("avm1.level").debug(
                "level placement id=" +
                std::to_string(reinterpret_cast<std::uintptr_t>(it->session.get())) +
                " sim=" + std::to_string(simulationFrameSequence) +
                " target=" + (it->levelObject
                    ? avmString(it->levelObject->get(QStringLiteral("__timelineTargetPath")))
                          .toStdString()
                    : std::string("-")) +
                " clock=" + std::to_string(it->session->avm1Clock) +
                " tick=" + std::to_string(it->session->tick) +
                " paused=" + std::to_string(it->session->paused) +
                " c/p=" + placementDigest(it->session->avm1Root) +
                " fresh=" + std::to_string(it->replacementFresh) +
                " nav=" + std::to_string(navigatedThisVisit) +
                " playing=" + std::to_string(it->levelObject
                    ? avmTruthy(it->levelObject->get(QStringLiteral("playing")))
                    : 1) +
                " quiet=" + std::to_string(it->session->lastQuietRefreshFrame) +
                " adv=" + std::to_string(it->session->quietRefreshAdvancedChildren));
        }
```

Behavior-neutral: it reads only, and it is gated on `NSR_TRACE_LEVEL_PLACEMENT`. It answered 266 records
per rabbitkiller duel run, the key line being
`id=94784207005328 sim=111 clock=23 tick=4 paused=1 c/p=8/0 fresh=0 nav=0 playing=0 quiet=4 adv=1`
(`debug-tmp/duel-rk-base.txt` plus `debug-tmp/duel-audit/rabbitkiller/nsr-base.worker.log`).

Reverted in this range (left in the tree, so do NOT re-apply): the `NSR_TRACE_UNPLACE_PATH` traces on the
three `unplaceTimelineNode` guards and the three `timelineDepthRemovedOnFrame` removal branches of
`AvmSession::refreshBoundTimeline`, the `NSR_TRACE_INSTANTIATE` trace at `src/avm_session.cpp:827`, the
`diagnosticRefreshSessionID`/`diagnosticFoldFromFrame`/`diagnosticFoldOwnerID` globals, and the
`placementBornBeforeFold` fold rule with its call-site folds at `src/avm_session_playhead.cpp:957`/`:1013`/`:1044`
and `src/session_avm1_actions.cpp:625`/`:647`. All measured neutral (`l2c` stayed 0, `first_div` 48,
sweep 13 reds) and are recorded as RULED OUT in `TODO.txt`.

### 2. `tests/make_fixtures.py` — the park-place fixture pair

Commit `70f2475`. Inserted right before the `# RabbitKiller's LEVEL frame shape as a gate` comment, after
`(out/'host-regeturl-level-playing-demo.swf').write_bytes(...)`. It generates
`tests/fixtures/park-place-level.swf` (five frames, one square per frame at a different x extent, each
frame ending with the level's own `ActionGotoFrame`+`Play` pair `0x81 0x06`, frame 4 placing a wide
square and stopping with the level's own `Stop` `0x07`) and `tests/fixtures/host-park-place-level-demo.swf`
(loads it into `_level2` once with `GetURL` + `SetTarget` + `GotoFrame 0` + `Play`, then plain host frames
only). Regenerated with `python3 tests/make_fixtures.py` → `Positive fixture validation failures: 0`,
`Generated 512 fixtures`.

It does NOT reproduce the rabbitkiller park gap (both engines answer `avm1.clip._level2.childCount` 0,
`debug-tmp/duel-rk-parkplace4.txt`), but it does expose a level entry-count off-by-one (NSR
`frameEntries` 6 against the reference's 5) worth pinning on the entry-count rung. It has no
`<stem>.assertions.json` yet, so the sweep does not check it.

### 3. `TODO.txt` — records only (`+143` lines, no code)

`TODO.txt` only gained RULED OUT entries and the next-rung wording; the fork's own TODO is complete and is
ignored on this side, so nothing there needs porting.

## Verification of this side (commands and results, container)

```
make -C build-container native-swf-runner runtime-tests -j6   # 0 " error:", debug-tmp/build-baseline2.txt
QT_QPA_PLATFORM=offscreen ./build-container/runtime-tests tests/fixtures   # 2181 assertions passed
python3 tests/fixture_tests.py --runner both                  # 40 fixtures x 2 engines, 13 failures (gate)
python3 debug-tmp/PythonTools/probe_runner.py --file debug-tmp/rkshotdiag-place.probe --runner both \
       --keep-going --game "SWF GAMES/RabbitKiller/rabbitkiller.swf" --dir debug-tmp/duel-audit/rabbitkiller --tag base
                                                              # first_div=48, nsr l2c=0 (debug-tmp/duel-rk-base.txt)
```

Red set file for this side: `debug-tmp/reds-baseline2.txt` (13 lines, equal to `debug-tmp/reds-foldkeeprevert.txt`).

## Merged the refactor fork into main (the PR the web fork would have carried)

Pushing to GitHub is unavailable here (no `gh`, no credentials: `git ls-remote origin` answers
`Invalid username or token`), so the same merge was done locally against the fork checkout:
`git remote add fork /var/home/Spidey1980/GithubProjects/NativeSwfRunner-refactor`, `git fetch fork`,
then `git merge -X ours -m "Merge the AVM1 action-dispatch refactor from the fork (188 commits since 74f9aa8)"
`fork/refactor/avm1-action-dispatch` -> merge commit `7aaca60`. `-X ours` was needed only for files main owns:
`TODO.txt` keeps main's records (the fork's own TODO is complete and is ignored on this side per the fork's
instructions). The merge-base is exactly the fork point `74f9aa8`, so the fork's 188 commits landed whole:
`src/session_avm1_actions.cpp` 2,499 -> 549 lines with the new `src/session_avm1_actions_helpers.cpp` (4,060
lines) and `src/session_avm1_actions_helpers.h` (124 lines), plus the fork's `src/avm_session.h` (+312),
`src/avm2.cpp`, `src/movie_avm1_lower.cpp`, `src/avm_session.cpp`, `src/avm_session_timeline.cpp`, `CMakeLists.txt`,
`tests/emit_assertions.py`, `tests/fixture_tests.py`, `AGENTS.md` and `README_FOR_CLAUDE_CODE.md`. After the merge
only the two main-side files differ from the fork branch (`git diff --name-only fork/refactor/avm1-action-dispatch
HEAD -- src tests lib CMakeLists.txt` -> `src/avm_session_playhead.cpp`, `tests/make_fixtures.py`), which is the
re-implementation this document describes: the placement digest (2 `NSR_TRACE_LEVEL_PLACEMENT` hits) and the
park-place fixture pair (4 `park-place-level` hits) are back in the tree unchanged, so nothing from this side
had to be re-typed.

Verified after the merge (container, `debug-tmp/build-merge.txt`, `debug-tmp/sweep-merge.txt`, `debug-tmp/reds-merge.txt`,
`debug-tmp/duel-rk-merged.txt`): build 0 ` error:`, `runtime-tests 2181 assertions passed`, sweep `40 fixtures x 2
engines, 13 failures` with the red set byte-equal to `debug-tmp/reds-baseline2.txt`, duel `first_div=48` and
`framecmp g1 changed=44266 (10.3%)` with NSR still `l2c=0 l2w=0 l2h=0` against the reference's `15 / 535.25 / 139.4` -
the refactor preserved behavior, and the rabbitkiller level bind gap is unchanged.
