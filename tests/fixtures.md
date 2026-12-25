# Fixture workflow

All fixture SWFs and assertion JSON are generated locally. Do not edit generated files directly
or add them to Git.

## Generate fixtures and assertions

From the repository root, regenerate the NativeSwfRunner fixtures, supported local Ruffle AVM1
trace fixtures, and all assertion JSON in one command:

```sh
python3 tests/make_fixtures.py
```

NativeSwfRunner-authored SWFs are written into `tests/fixtures/`. Supported Ruffle SWFs and their
required fixture side files are copied into `tests/fixtures/ruffle-import/`; the import excludes
Ruffle's `test.toml` and expected-output files. The imported fixture sources remain in the sibling
`../RuffleTrace` checkout. Unsupported Ruffle cases remain listed by
`python3 tests/import_ruffle_fixtures.py --list` for adapter work.

At the end of generation, `tests/make_fixtures.py` invokes `tests/emit_assertions.py`, the only
writer of fixture assertion JSON:

- Hand-authored fixture scalar checks come from its `EXPECT` table and are emitted beside the
  root-level generated SWFs.
- Imported Ruffle assertions contain the original Flash trace, iteration mode/count, known-failure
  status, and SHA-256 hashes for the source SWF, `test.toml`, and expected trace in each generated
  `trace.assertions.json`.
- The import runner checks the emitted hashes against both the Ruffle checkout and the generated SWF
  copy before using the trace as its baseline. It preserves Ruffle-red cases and reports them for
  review.

The generated Ruffle import subtree is ignored by Git, as are generated SWFs and assertion JSON.
Regenerate both SWFs and assertion JSON after updating the Ruffle checkout so their source hashes
and expectations stay aligned.

## ActionTrace instrumentation

`tests/swf_builder.py` provides `addActionTrace(message)`, which returns a stack-balanced
`ActionPush(string)` plus AVM1 `ActionTrace` (`0x26`) sequence. Insert it at an authored execution
point inside a `DoAction` body, or call `SWFBuilder.addActionTrace(message)` to append a root
`DoAction` tag. NSR already implements `ActionTrace` and writes the consumed value to its
`avm1.trace` log channel.

Imported-fixture instrumentation is opt-in: pass `--action-trace` with `--runner triple` when the
diagnostic value justifies the timing overhead. It adds an entry marker to each `DoAction` in
disposable copies only when Adobe can baseline the instrumented trace. The generated Ruffle copies
and source fixtures remain unmodified. The injector supports FWS, CWS, and ZWS containers. For game investigations, use
`debug-tmp/PythonTools/instrument_game_swf.py` with one or more `--point` arguments to write a
separate debug SWF. Accepted locations are `root:FRAME[:SCRIPT]` and
`root/sprite:ID:FRAME[:SCRIPT]`; `--all` marks every supported `DoAction` block.

Ruffle's FlashPlayer test utility launches the fixture but does not replay its `input.json` events.
For interactive imported fixtures, Adobe comparison is therefore marked unsupported by the adapter;
NSR replays frame waits and mouse move/left-button events, and Ruffle runs the fixture's native test.

`ActionPush(string)` + `ActionTrace` pushes one value and immediately consumes it, preserving the
prior stack depth and underlying values. It still adds AVM1 dispatches and synchronous logging;
timing-sensitive SWFs, instruction limits, frame pacing, and external-load completion can change.
Treat instrumented runs as diagnostics, not parity or performance measurements.

## Run

Run scalar fixture checks with:

```sh
python3 tests/fixture_tests.py --runner both
```

Run one imported trace fixture against Adobe, Ruffle, and NSR inside `strata-box`:

```sh
python3 tests/import_ruffle_fixtures.py --runner triple --fixture avm1/call
```

The importer runs in ascending SWF header version order. Use `--swf-version`
once or more to select versions, independently of the Flash player version
in the test metadata. For example, to compare SWF 4 traces with both engines
and the checked-in Flash output, run the following in `strata-box`.

```sh
python3 tests/import_ruffle_fixtures.py --runner duel --swf-version 4
```

`--list` includes the header version and reports deferred cases separately.
`NSR_BINARY` selects an alternate worker, such as the Release build.
An NSR crash, timeout or unsupported input is recorded in the report and
makes the run fail. The remaining fixtures still run.

Add `--action-trace` only for a diagnostic run that should compare instrumented copies:

```sh
python3 tests/import_ruffle_fixtures.py --runner triple --fixture avm1/call --action-trace
```

The imported-trace run report and worker logs are saved under ignored `debug-tmp/ruffle-import/`.

## Place Holder and test strings

Do not use and game tite or otherwise possible branded strign from the corpus for test of placeholder text. You may use /docs/the_erudites_lorem_ipsum.txt as placeholder text.
