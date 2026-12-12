# Shared Duel Probe Runner

`debug-tmp/PythonTools/probe_runner.py` drives the same route against NativeSwfRunner (NSR) and the local headless Ruffle worker. Keep route files and captures in `debug-tmp/`; the game corpus is user-owned.

## Build the Ruffle worker

The reference worker is `../RuffleTrace/core/examples/avm1_debug_worker.rs`. Build it from the Ruffle checkout when that source changes:

```bash
cd ../RuffleTrace
cargo build --offline -j 10 --package ruffle_core --example avm1_debug_worker
```

The binary is `../RuffleTrace/target/debug/examples/avm1_debug_worker`.

The worker needs both pieces below for local external SWFs:

- `NullNavigatorBackend::with_base_path` rooted at the loaded SWF's parent directory. The default `NullNavigatorBackend::new()` has no base path, so relative URLs such as `level2.swf` cannot be resolved.
- A `NullExecutor` that lives as long as the player. Drop the player lock, call `executor.run()` after each frame or input step, then reacquire the lock. This polls the spawned loader futures; player ticks alone do not drain them.

The Ruffle worker reads its game path from `debug-tmp/json/worker.json`. The shared runner temporarily points that file at `--game` and restores the previous contents when the run ends. Run the driver from the NativeSwfRunner repository root so both workers use the same asset-relative game path.

## Route syntax

The route file uses `[points]` for named click coordinates and `[steps]` for the shared action order. A `click` sends mouse move, press, one frame of held input, then release. `shot` captures the current stage from both engines and reports a pixel comparison. `dump` compares shared debug scalars; observer-only keys are advisory.

Example route:

```ini
[points]
start = 610 275

[steps]
tick = 90 dt=0.04
click = start
tick = 20 dt=0.8
shot = f1
```

Run it from the repository root:

```bash
python3 debug-tmp/PythonTools/probe_runner.py \
  --file debug-tmp/duel-audit/rabbitkiller/rabbitkiller-clickshot.probe \
  --runner both \
  --game 'SWF GAMES/RabbitKiller/rabbitkiller.swf' \
  --dir debug-tmp/duel-audit/rabbitkiller \
  --tag doc-proof \
  --keep-going
```

For routes that include `dump`, add `--keep-going` if the expected early state difference should not stop the route before the screenshot. Route keys are literal; `[poll]` keys must match the exact worker scalar names.

## RabbitKiller external-level probe

RabbitKiller needs its startup timeline to reach the start screen before clicking. In the captured duel, 90 ticks at `0.04` seconds brought both players to the start state. The start button was at `(610, 275)`. After clicking, 20 ticks at `0.8` seconds let the worker finish loading and advancing the external levels before `shot = f1`.

The successful run used the route `debug-tmp/duel-audit/rabbitkiller/rabbitkiller-clickshot.probe` with `--tag doc-proof --keep-going`. Its post-click Ruffle state reported `_level2.currentFrame=5`, `_level2.childCount=16`, `_level3.currentFrame=5`, and `_level3.childCount=11`. The Ruffle capture `ruffle-doc-proof-f1.frame.png` showed gameplay instead of the loading card. The frame comparison reported a 10.3% pixel difference from NSR, so the run verifies that both external levels appeared; it does not claim pixel parity.

Clicking at `(610, 275)` after only 30 startup ticks hit the loading state and left the placeholder visible. The worker's relative-file navigator and executor were already configured correctly; waiting for the game to reach its start state, then allowing the load to advance, made the external levels appear.
