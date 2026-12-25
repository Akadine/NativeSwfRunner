# Ruled-out experiments

Measured approaches that were reverted or not retained are recorded here so
future work does not repeat them without new evidence. Probe and benchmark
artifacts remain under `debug-tmp/`.

## Rendering and image work

- **Regressive — 2×1 supersample plus vector antialiasing.** It reduced the
  `alphabase56` framecmp residual by only 0.1 percentage point (0.9%→0.8%) but
  raised the 60-frame Release benchmark from 12.30 to 34.23 ms/requested frame.
  Keep the 1×1 direct-AA path instead. Evidence:
  `debug-tmp/alphabase56/perf/release-aa2x1.txt` and
  `release-final-repeat.txt`.
- **Neutral — hoist `QImage::constScanLine` out of the pixel loop.** Debug
  resolve time fell about 4%, but the Release benchmark moved only 17.27→17.10
  ms/requested frame, within run-to-run noise. Reverted; direct AA remains the
  measured high-DPI win. Evidence:
  `debug-tmp/alphabase56/perf/release-before-benchmark.txt`,
  `release-after-row-hoist.txt`, and `phase-benchmark.txt`.

## Input and navigation

- **Neutral — derive input hit-test time from the parked root's currentFrame.**
  This did not make Psychedelic Kitten Snake's Left keypress reach its nested
  button; the key-button candidate remained 0 and the snake kept its default
  direction. Do not retry without changing runtime-clone traversal. Evidence:
  `debug-tmp/duel-audit/psychedelic-kitten-snake/duel-fix-key.probe.txt` and
  `nsr-fix-key.worker.log`; reproduced with
  `debug-tmp/duel-audit/psychedelic-kitten-snake/controls.probe`.

## `alphabase56` player-pass ordering

- **Neutral — skip player-pass Goto destinations during the pre-root drain.**
  Letting the post-root drain consume them left `first_div=18897` unchanged.
  Reverted; the two-phase split did not affect this route. Evidence:
  `debug-tmp/alphabase56/duel-space-after-demo-two-phase-destinations.probe.txt`.
- **Neutral — assign the clip sequence/player-pass flag to queued
  `runParentFrameScript` entries.** It did not move `first_div=18897`, and the
  live route did not enqueue that path during an active pass. Reverted pending
  a fixture that exercises it. Evidence:
  `debug-tmp/alphabase56/duel-space-after-demo-source-sequence-entry.probe.txt`,
  `duel-child-goto-entry-order-queue.probe.txt`; runtime-tests remained at
  2,762 passing assertions.
- **Regressive — promote every Goto-bound child frame entry into the current
  player pass by its child clip sequence.** The generated
  `avm1-goto-bound-child-player-pass-order-demo.swf` control expected Ruffle's
  `order=243`; the candidate changed NSR to `order=234`. The child ran ahead of
  the already queued root action. Reverted; keep the fixture as a regression
  control while tracing the live source Goto. Evidence:
  `debug-tmp/alphabase56/duel-goto-bound-child-player-pass-live-root.probe.txt`
  (baseline 243 on both engines) and
  `duel-goto-bound-child-player-pass-candidate.probe.txt` (NSR 234 / Ruffle
  243).
- **Regressive — promote only children with a preassigned global clip sequence
  into the current player pass.** This moved alphabase56's no-SPACE
  `first_div` from 34,910 to 32,928, but the first mismatch became the child
  `rotat.move` Stop running before the sibling `x4y2` Goto. The exploratory
  existing-child control also stayed red (NSR `order=32`, Ruffle `order=23`).
  The candidate was reverted; do not treat an existing sequence alone as proof
  that a destination entry belongs in the current regular pass. Evidence:
  `debug-tmp/alphabase56/duel-post-preassigned-sequence-merge.probe.txt`,
  `duel-post-clip-sequence-merge.probe.txt`, and
  `nsr-existing-child-post-candidate.worker.log`.

## `destdeux` playback and timeline work

- **Neutral — skip the final full timeline bind when a frame has no AVM1 action
  records.** It did not improve playback; the profiler still showed two full
  walks at about 59–68 ms/tick. The same 30-frame active worker setup and
  `tick(1/15); render()` loop at 2.25× took 3.463 s before and 3.645 s after.
  The guard was reverted. Evidence:
  `debug-tmp/destdeux/name-entry/raw-playback-worker.log` and
  `raw-playback-worker-optimized.log` (`NSR_PROFILE_FRAMES=1`,
  `NSR_TRACE_WORKER_TIMING=1`).
- **Regressive — fit live output to the full widget.** It produced 1.723× and
  6.4 FPS in the offscreen GUI; an explicit 1× override produced 13.6 FPS, and
  `worker.render_avg_ms` fell from 103.103 to 35.092. The live policy uses
  device-pixel ratio, not widget dimensions. Evidence:
  `debug-tmp/destdeux/name-entry/gui-scale-fit.trace.log` and
  `gui-scale-one.trace.log`.
- **Neutral — skip child frame-script refresh after an empty first pass.** The
  prepass skipped no pass in the active route (`child_pass_skips=0`), because
  it conservatively sees active child scripts even when that tick dispatches
  zero AVM1 records. The conditional was reverted. Evidence:
  `debug-tmp/destdeux/name-entry/nsr-gui-dpr-active-profile-optimized.worker.log`.
- **Neutral — replace hot timeline-walker property-key literals with
  `QStringLiteral`.** The identical active Release profile measured 56.7–71.6
  ms full refreshes with literals and 52.3–58.4 ms after reverting them; no
  improvement. Evidence:
  `debug-tmp/destdeux/name-entry/nsr-gui-dpr-active-literal-profile.worker.log`
  and `nsr-gui-dpr-active-literal-control.worker.log` (route:
  `debug-tmp/destdeux/name-entry/gui-dpr-active-profile.probe`).
