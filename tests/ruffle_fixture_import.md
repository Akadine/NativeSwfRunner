# Ruffle AVM1 fixture adapter

`import_ruffle_fixtures.py` discovers SWFs in the local `../RuffleTrace/tests/tests/swfs/avm1`
checkout and runs compatible trace fixtures without copying them into the repository. The
original fixture files remain untouched; each run creates a scratch tree and report under
`debug-tmp/ruffle-import/`.

Run from the `strata-box` container so the Ruffle harness, its Rust dependencies, and the Adobe
debugger's Linux libraries are available:

```sh
python3 tests/import_ruffle_fixtures.py --list
python3 tests/import_ruffle_fixtures.py --runner triple --fixture avm1/call
python3 tests/import_ruffle_fixtures.py --runner triple --limit 20
python3 tests/import_ruffle_fixtures.py --runner triple --ruffle-red-only
```

The runner choices are `nsr`, `ruffle`, `adobe`, `duel` (NSR plus Ruffle), and `triple`. Triple
runs call Ruffle's `cargo testutils execute` to capture the separate Adobe Flash standalone
debugger configured in `../RuffleTrace/.flash_players.toml`; it then runs Ruffle's own regression
test harness and NSR against the same captured trace. If Adobe is unavailable, both engines use
Ruffle's checked-in `output.txt`, which Ruffle documents as the Flash expected trace. The report
also compares any live Adobe capture with that checked-in output so player-version and harness
differences remain visible.

The local Adobe debugger wrapper starts Xvfb with TCP listening disabled and runs the player in
a bubblewrap network namespace. The filesystem is read-only except for the temporary Flash HOME
created by Ruffle's harness. The debugger is selected by player version in the ignored
`.flash_players.toml`; this checkout currently has a version 32 Linux x86_64 debugger installed.

Ruffle-known-failure fixtures are not filtered out. The adapter removes Ruffle's
`known_failure` override only in the disposable test copy, ensuring Ruffle is compared against
the Adobe trace rather than `output.ruffle.txt`. A Ruffle mismatch is tagged `RUFFLE-RED REVIEW`
and sorted after passing cases. This explicitly identifies cases where NSR could otherwise
copy behavior that Ruffle itself does not match to Adobe.

The adapter supports one trace SWF per directory with `num_ticks` or `num_frames`, a checked-in
`output.txt`, and no unhandled input, rendering, audio, approximation, compiler, or socket
requirements. `num_ticks` uses elapsed-time worker ticks and honors Ruffle's millisecond
`tick_rate`; `num_frames` uses the worker's deterministic `frame` command. `--list` reports every
deferred fixture and its reason; these cases remain visible rather than being silently dropped.

When a configured Adobe debugger is available, every disposable SWF copy is instrumented with a
stack-balanced `ActionTrace` marker at each `DoAction` block entry. Adobe, Ruffle, and NSR then run
the same instrumented bytes; injected marker lines are removed only for Adobe's comparison against
the original checked-in trace. FWS, CWS, and ZWS containers are preserved. Source SWFs in the
Ruffle checkout are never modified. Game diagnostics use
`debug-tmp/PythonTools/instrument_game_swf.py` with `--point` selectors to make a separate debug
copy with markers at selected root or sprite frame scripts.

Reports include the baseline source, per-engine status, first divergence details, Ruffle-red
review markers, and links to captured traces and complete Ruffle harness logs in the run folder.
