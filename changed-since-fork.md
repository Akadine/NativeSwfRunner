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
 src/session_playhead.cpp | 39 ++++++++++++++++++++++++++++++++++++++++
 tests/make_fixtures.py   | 48 ++++++++++++++++++++++++++++++++++++++++++++++++
 2 files changed, 87 insertions(+)
```

### 1. `src/session_playhead.cpp` — env-gated placement digest (diagnostic only)

Commit `e903535` (`chore(session): trace loaded-level placement counts per credit visit`), extended by
`6bc476c` with the session id and refresh state. It is one block inserted inside the loaded-level loop of
`Session::advance(double seconds)` in `src/session_playhead.cpp`, immediately after the block that sets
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
`Session::refreshBoundTimeline`, the `NSR_TRACE_INSTANTIATE` trace at `src/session.cpp:827`, the
`diagnosticRefreshSessionID`/`diagnosticFoldFromFrame`/`diagnosticFoldOwnerID` globals, and the
`placementBornBeforeFold` fold rule with its call-site folds at `src/session_playhead.cpp:957`/`:1013`/`:1044`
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
