#!/usr/bin/env python3
"""Run simple Ruffle AVM1 fixtures against Adobe Flash, Ruffle, and NSR.

Ruffle's tests/swfs/avm1 tree remains the source of fixtures and metadata. This
adapter creates disposable per-run copies under debug-tmp, uses Ruffle's
`cargo testutils execute` command for the separately installed Adobe debugger,
and uses Ruffle's own regression test harness for its comparison. Ruffle-red
fixtures stay in the run and are listed last for review.

Run this from the Ubuntu strata-box so its Ruffle test binary and isolated Adobe
debugger are available:

    python3 tests/import_ruffle_fixtures.py --runner triple --fixture call
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import threading
import tomllib

ROOT = pathlib.Path(__file__).resolve().parents[1]
RUFFLE = ROOT.parent / "RuffleTrace"
RUFFLE_SWFS = RUFFLE / "tests/tests/swfs"
RUFFLE_TESTUTILS = RUFFLE / "target/debug/tests"
FLASH_CONFIG = RUFFLE / ".flash_players.toml"
RUFFLE_TEST_BIN_GLOB = RUFFLE / "target/debug/build/tests/*/out/tests-*"
NSR = pathlib.Path(os.environ.get("NSR_BINARY", ROOT / "build-container/native-swf-runner"))
REPORT_ROOT = ROOT / "debug-tmp/ruffle-import"
sys.path.insert(0, str(ROOT / "tests"))
from swf_action_instrumenter import instrument_swf_bytes, swf_body, swf_frame_header_end

SUPPORTED_KEYS = {
    "num_ticks", "num_frames", "tick_rate", "known_failure", "player_options",
    "log_warnings", "sleep_to_meet_frame_rate", "swf", "swf_path", "output_path",
}
SUPPORTED_PLAYER_OPTIONS = {"version"}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", choices=("nsr", "ruffle", "adobe", "duel", "triple"),
                        default="triple")
    parser.add_argument("--fixture", help="fixture ID/name substring, e.g. avm1/call")
    parser.add_argument("--swf-version", "--onlyVersion", type=int, action="append", metavar="N",
                        help="select movies by SWF header version (repeatable)")
    parser.add_argument("--limit", type=int, help="run at most N compatible fixtures")
    parser.add_argument("--list", action="store_true", help="list candidates without running")
    parser.add_argument("--action-trace", action="store_true",
                        help="instrument disposable SWFs at each DoAction entry (timing-affecting diagnostic)")
    parser.add_argument("--ruffle-red-only", action="store_true",
                        help="re-run fixtures marked Ruffle-red in a previous report")
    return parser.parse_args()


def read_toml(path: pathlib.Path) -> dict:
    with path.open("rb") as handle:
        return tomllib.load(handle)


def fixture_files(directory: pathlib.Path, options: dict) -> tuple[pathlib.Path | None, pathlib.Path | None]:
    swf_value = options.get("swf", options.get("swf_path", "test.swf"))
    output_value = options.get("output_path", "output.txt")
    swf = directory / str(swf_value).lstrip("/")
    output = directory / str(output_value).lstrip("/")
    if not swf.is_file():
        swfs = sorted(directory.glob("*.swf"))
        swf = swfs[0] if len(swfs) == 1 else None
    return (swf if swf and swf.is_file() else None,
            output if output.is_file() else None)


def discover(filter_text: str | None) -> tuple[list[dict], list[dict]]:
    ready: list[dict] = []
    deferred: list[dict] = []
    avm1_root = RUFFLE_SWFS / "avm1"
    for toml_path in sorted(avm1_root.rglob("test.toml")):
        directory = toml_path.parent
        name = directory.relative_to(avm1_root).as_posix()
        fixture_id = f"avm1/{name}"
        if filter_text:
            selector = filter_text.casefold()
            if selector.startswith("avm1/"):
                if selector != fixture_id.casefold():
                    continue
            elif selector not in fixture_id.casefold():
                continue
        try:
            options = read_toml(toml_path)
            swf, output = fixture_files(directory, options)
        except Exception as error:
            deferred.append({"name": name, "reason": f"invalid test.toml: {error}"})
            continue
        version = None
        if swf:
            with swf.open("rb") as handle:
                header = handle.read(4)
            if len(header) == 4:
                version = header[3]
        iteration_mode = "frames" if "num_frames" in options else "ticks"
        count = options.get("num_frames", options.get("num_ticks"))
        extra = sorted(set(options) - SUPPORTED_KEYS)
        player_extra = sorted(set(options.get("player_options", {})) - SUPPORTED_PLAYER_OPTIONS)
        reason = None
        if not isinstance(count, int) or count <= 0:
            reason = "needs a positive num_ticks or num_frames"
        elif swf is None:
            reason = "SWF path is missing or ambiguous"
        elif output is None:
            reason = "no checked-in Flash expected output.txt"
        elif extra:
            reason = "uses unsupported test.toml options: " + ", ".join(extra)
        elif player_extra:
            reason = "uses unsupported player options: " + ", ".join(player_extra)
        if reason:
            deferred.append({"name": name, "swf_version": version, "reason": reason})
            continue
        ready.append({
            "name": name,
            "path": directory,
            "generated_path": ROOT / "tests/fixtures/ruffle-import" / directory.relative_to(avm1_root),
            "emitted_assertions": ROOT / "tests/fixtures/ruffle-import" /
                directory.relative_to(avm1_root) / "trace.assertions.json",
            "toml": toml_path,
            "options": options,
            "swf": swf,
            "swf_version": version,
            "expected": output,
            "iterations": count,
            "iteration_mode": iteration_mode,
            "known_failure": bool(options.get("known_failure", False)),
        })
    return ready, deferred


def find_ruffle_harness() -> pathlib.Path:
    candidates = sorted(RUFFLE.glob(str(RUFFLE_TEST_BIN_GLOB.relative_to(RUFFLE))),
                        key=lambda path: path.stat().st_mtime, reverse=True)
    for candidate in candidates:
        if candidate.is_file() and os.access(candidate, os.X_OK):
            try:
                help_text = subprocess.run([str(candidate), "--help"], capture_output=True,
                                           text=True, timeout=5).stdout
            except (OSError, subprocess.SubprocessError):
                continue
            if "[FILTER]" in help_text and "--test-threads" in help_text:
                return candidate
    raise RuntimeError(
        "Ruffle regression harness is not built. From RuffleTrace run "
        "`cargo test -p tests --test tests -- --list` inside strata-box."
    )


def flash_versions() -> set[int]:
    if not FLASH_CONFIG.is_file():
        return set()
    try:
        return {int(p["version"]) for p in read_toml(FLASH_CONFIG).get("players", [])
                if pathlib.Path(p["path"]).exists()}
    except (OSError, ValueError, KeyError, tomllib.TOMLDecodeError):
        return set()


def scratch_fixture(fixture: dict, run_dir: pathlib.Path,
                    add_action_trace: bool) -> pathlib.Path:
    """Create a disposable fixture copy, optionally marking every DoAction entry."""
    target = run_dir / "tests/swfs/avm1" / fixture["name"]
    shutil.rmtree(target, ignore_errors=True)
    target.mkdir(parents=True, exist_ok=True)
    source_root = fixture["generated_path"]

    def copy_tree(source_dir: pathlib.Path, destination_dir: pathlib.Path) -> None:
        destination_dir.mkdir(parents=True, exist_ok=True)
        for source in source_dir.iterdir():
            if source.name in {"test.toml", "output.txt", "output.ruffle.txt",
                               "trace.assertions.json"}:
                continue
            destination = destination_dir / source.name
            if source.is_dir():
                copy_tree(source, destination)
            elif add_action_trace and source.suffix.lower() == ".swf":
                instrumented, markers = instrument_swf_bytes(source.read_bytes(), all_actions=True)
                destination.write_bytes(instrumented)
                fixture.setdefault("action_trace_markers", []).extend(markers)
            else:
                destination.symlink_to(source.resolve())

    copy_tree(source_root, target)
    test_toml = fixture["toml"].read_text()
    # Ruffle's native-known-failure policy compares with output.ruffle.txt. For
    # this independent audit, force its harness to compare against Adobe output.
    test_toml = re.sub(r"(?m)^known_failure\s*=.*$", "known_failure = false", test_toml)
    test_toml = re.sub(r"(?m)^known_failure\.[\w-]+\s*=.*\n", "", test_toml)
    (target / "test.toml").write_text(test_toml)
    output_target = target / str(fixture["options"].get("output_path", "output.txt")).lstrip("/")
    output_target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(fixture["expected"], output_target)
    return target


def command_result(command: list[str], *, cwd: pathlib.Path, env: dict[str, str], timeout: int = 120) -> subprocess.CompletedProcess:
    return subprocess.run(command, cwd=cwd, env=env, text=True, capture_output=True,
                          timeout=timeout, check=False)


def run_adobe(fixture: dict, target: pathlib.Path, scratch_root: pathlib.Path) -> tuple[str, str]:
    try:
        adobe_input_events = fixture_mouse_events(fixture)
    except NotImplementedError as error:
        return "UNSUPPORTED", str(error)
    if adobe_input_events:
        return "UNSUPPORTED", "Ruffle FlashPlayer testutils launches the SWF but does not replay input.json"
    available = flash_versions()
    version = int(fixture["options"].get("player_options", {}).get("version", 32))
    if version not in available:
        return "UNAVAILABLE", f"no configured Adobe debugger for player version {version}"
    env = dict(os.environ)
    env["LOCAL_RUFFLE_TESTS_SWFS_DIR"] = str(scratch_root / "tests/swfs")
    env["FLASH_PLAYERS_TEST_CONFIG"] = str(FLASH_CONFIG)
    seconds_per_iteration = iteration_seconds(fixture)
    timeout_seconds = min(max(fixture["iterations"] * seconds_per_iteration * 2.0 + 3.0, 4.0), 180.0)
    result = command_result(
        ["cargo", "testutils", "execute", f"avm1/{fixture['name']}", "--save-output",
         "--max-duration", f"{timeout_seconds:.1f}", "--max-idle", "1.5"],
        cwd=RUFFLE, env=env, timeout=int(timeout_seconds + 30),
    )
    generated = target / str(fixture["options"].get("output_path", "output.txt")).lstrip("/")
    if result.returncode != 0 or not generated.is_file():
        detail = (result.stdout + result.stderr)[-3000:]
        return "ERROR", detail or f"Adobe testutils exited {result.returncode}"
    return "CAPTURED", generated.read_text(errors="replace")


def run_ruffle(fixture: dict, harness: pathlib.Path, scratch_root: pathlib.Path,
               log_path: pathlib.Path) -> tuple[str, str]:
    env = dict(os.environ)
    env["RUFFLE_TEST_OPTS"] = "--compile-mode use-precompiled"
    result = command_result([str(harness), f"avm1/{fixture['name']}", "--exact",
                             "--test-threads=1"], cwd=scratch_root, env=env, timeout=180)
    transcript = result.stdout + result.stderr
    log_path.write_text(transcript)
    status = "PASS" if result.returncode == 0 and "1 passed" in result.stdout else "RED"
    return status, transcript


def first_divergence_line(transcript: str) -> str:
    after_diff = transcript.split("Diff < left / right > :", 1)
    if len(after_diff) == 2:
        shared_lines = 0
        for line in after_diff[1].splitlines():
            stripped = line.lstrip()
            if stripped.startswith(("<", ">")):
                return f"line {shared_lines + 1}: {stripped[0]}{stripped[1:]}"
            if stripped:
                shared_lines += 1
    match = re.search(r"\((\d+):\d+\)", transcript)
    if match:
        return f"line {match.group(1)}"
    match = re.search(r"line (\d+)", transcript, re.IGNORECASE)
    return f"line {match.group(1)}" if match else "unknown (see per-fixture log)"


def frame_rate(swf: pathlib.Path) -> float:
    _, body, _ = swf_body(swf.read_bytes())
    rate_offset = swf_frame_header_end(body) - 4
    raw_rate = int.from_bytes(body[rate_offset:rate_offset + 2], "little")
    return max(raw_rate / 256.0, 1.0)


def iteration_seconds(fixture: dict) -> float:
    if fixture["iteration_mode"] == "ticks" and "tick_rate" in fixture["options"]:
        # Ruffle defines tick_rate in milliseconds per player tick.
        return max(float(fixture["options"]["tick_rate"]) / 1000.0, 0.001)
    return 1.0 / frame_rate(fixture["swf"])


def read_worker_message(proc: subprocess.Popen[bytes]) -> dict | None:
    while True:
        line = proc.stdout.readline() if proc.stdout else b""
        if not line:
            return None
        if line.lstrip().startswith(b"{"):
            message = json.loads(line)
            if message.get("type") == "error":
                raise RuntimeError(f"NSR worker error: {message!r}")
            if message.get("type") != "sound":
                return message


def consume_frame(proc: subprocess.Popen[bytes]) -> None:
    marker = proc.stdout.readline().split() if proc.stdout else []
    if len(marker) != 2 or not marker[0].startswith(b"@FRAME"):
        raise RuntimeError("NSR worker did not send a frame payload marker")
    remaining = int(marker[1])
    while remaining:
        chunk = proc.stdout.read(min(remaining, 1024 * 1024)) if proc.stdout else b""
        if not chunk:
            raise RuntimeError("NSR worker sent a short image frame")
        remaining -= len(chunk)


def fixture_mouse_events(fixture: dict) -> list[dict | None]:
    """Load the fixture's mouse events, with None marking Ruffle's frame wait."""
    source = fixture["path"] / "input.json"
    generated = fixture["generated_path"] / "input.json"
    if not source.is_file():
        return []
    if not generated.is_file() or generated.read_bytes() != source.read_bytes():
        raise RuntimeError(f"Stale or missing generated Ruffle input: {generated}")
    events = json.loads(source.read_text())
    supported = {"Wait", "MouseMove", "MouseDown", "MouseUp"}
    for event in events:
        event_type = event.get("type")
        if event_type not in supported:
            raise NotImplementedError(f"NSR input adapter does not support {event_type}")
        if event_type in {"MouseDown", "MouseUp"} and event.get("btn", "Left") != "Left":
            raise NotImplementedError(f"NSR input adapter does not support {event.get('btn')} mouse input")
    return [None if event["type"] == "Wait" else event for event in events]


def run_nsr(fixture: dict, log_path: pathlib.Path) -> tuple[str, str]:
    if not NSR.is_file():
        return "UNAVAILABLE", f"NSR worker executable missing: {NSR}"
    try:
        input_events = fixture_mouse_events(fixture)
    except NotImplementedError as error:
        return "UNSUPPORTED", str(error)
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen",
               NSR_LOG_LEVEL=os.environ.get("NSR_LOG_LEVEL", "info"),
               NSR_DISABLE_ANTIALIASING="1", NSR_AVM1_TRACE_JSON="1")
    with log_path.open("w") as log:
        proc = subprocess.Popen([str(NSR), "--worker", str(fixture["swf"])], cwd=ROOT,
                                env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=log)
        watchdog = threading.Timer(120, proc.kill)
        watchdog.start()
        try:
            assert proc.stdin is not None
            proc.stdin.write(b'{"command":"negotiate","frames":"raw-rgba8888"}\n')
            proc.stdin.flush()
            ready = read_worker_message(proc)
            if ready is None:
                raise RuntimeError("NSR exited before worker negotiation")
            if ready.get("type") != "ready":
                raise RuntimeError(f"unexpected NSR greeting: {ready!r}")
            fixture["worker_playable"] = ready.get("playable")
            while True:
                message = read_worker_message(proc)
                if message is None:
                    raise RuntimeError("NSR exited before the initial frame")
                if message.get("type") == "frame":
                    consume_frame(proc)
                    break
            # --worker opens in Runner-paused mode. Ruffle's regression runner
            # uses autoplay, so resume before advancing fixture iterations.
            proc.stdin.write(b'{"command":"resume"}\n')
            proc.stdin.flush()
            if read_worker_message(proc) is None:
                raise RuntimeError("NSR exited while resuming the movie")
            event_index = 0

            def consume_frame_inputs():
                nonlocal event_index
                while event_index < len(input_events):
                    event = input_events[event_index]
                    event_index += 1
                    if event is None:
                        break
                    kind = event["type"]
                    position = event.get("pos", [0, 0])
                    input_command = {
                        "command": "input",
                        "event": "mousemove" if kind == "MouseMove" else "mouse",
                        "x": float(position[0]),
                        "y": float(position[1]),
                        "pressed": kind == "MouseDown",
                    }
                    proc.stdin.write((json.dumps(input_command) + "\n").encode())
                    proc.stdin.flush()
                    if kind != "MouseMove":
                        while True:
                            input_reply = read_worker_message(proc)
                            if input_reply is None:
                                raise RuntimeError("NSR exited while applying fixture input")
                            if input_reply.get("type") == "input-accepted":
                                break

            # Session.open already evaluates the initial frame; Ruffle's
            # regression runner includes it in `num_frames`.
            if fixture["iteration_mode"] == "frames":
                consume_frame_inputs()
            iteration_count = fixture["iterations"] - (
                1 if fixture["iteration_mode"] == "frames" else 0
            )
            seconds = iteration_seconds(fixture) if fixture["iteration_mode"] == "ticks" else None
            for _ in range(iteration_count):
                if fixture["iteration_mode"] == "frames":
                    command = {"command": "frame"}
                else:
                    command = {"command": "tick", "seconds": seconds}
                proc.stdin.write((json.dumps(command) + "\n").encode())
                proc.stdin.flush()
                message = read_worker_message(proc)
                if message is None or message.get("type") != "advanced":
                    raise RuntimeError(f"unexpected NSR tick response: {message!r}")
                consume_frame_inputs()
            proc.stdin.write(b'{"command":"quit"}\n')
            proc.stdin.flush()
            proc.wait(timeout=10)
            if proc.returncode:
                raise RuntimeError(f"NSR exited with status {proc.returncode}")
        except Exception:
            proc.kill()
            proc.wait()
            raise
        finally:
            watchdog.cancel()
    trace = []
    for line in log_path.read_text(errors="replace").split("\n"):
        if line.startswith('{"trace":'):
            trace.append(json.loads(line)["trace"])
            continue
        # Older workers expose only single-line records.
        match = re.match(r"\[INFO\] \[avm1\.trace\] (.*)$", line)
        if match:
            trace.append(match.group(1))
    return "OK", "\n".join(trace) + ("\n" if trace else "")


def compare(expected: str, actual: str) -> tuple[str, str]:
    left = expected.replace("\r\n", "\n").splitlines()
    right = actual.replace("\r\n", "\n").splitlines()
    for index, (want, got) in enumerate(zip(left, right), 1):
        if want != got:
            return "RED", f"line {index}: expected={want!r} actual={got!r}"
    if len(left) != len(right):
        index = min(len(left), len(right)) + 1
        want = left[index - 1] if index <= len(left) else "<EOF>"
        got = right[index - 1] if index <= len(right) else "<EOF>"
        return "RED", f"line {index}: expected={want!r} actual={got!r}"
    return "PASS", "trace output matches expected output"


def without_action_trace_markers(trace: str) -> str:
    """Remove only our injected marker lines before source-baseline comparison."""
    return "".join(line for line in trace.splitlines(keepends=True)
                   if not line.startswith("NSRDBG:"))


def main() -> int:
    args = parse_args()
    ready, deferred = discover(args.fixture)
    if args.swf_version:
        ready = [f for f in ready if f["swf_version"] in args.swf_version]
        deferred = [f for f in deferred if f.get("swf_version") in args.swf_version]
    ready.sort(key=lambda f: (f["swf_version"] or 0, f["name"]))
    if args.ruffle_red_only:
        previous_reports = sorted(REPORT_ROOT.glob("*/report.json"), key=lambda path: path.stat().st_mtime,
                                  reverse=True)
        if not previous_reports:
            print("No prior importer report is available for --ruffle-red-only", file=sys.stderr)
            return 2
        previous = json.loads(previous_reports[0].read_text())
        red_names = {row["fixture"] for row in previous["results"] if row.get("ruffle_red_review")}
        ready = [fixture for fixture in ready if fixture["name"] in red_names]
    if args.limit is not None:
        ready = ready[:max(0, args.limit)]
    if args.list:
        for fixture in ready:
            mark = " RUFFLE_KNOWN_FAILURE" if fixture["known_failure"] else ""
            unit = "frames" if fixture["iteration_mode"] == "frames" else "ticks"
            print(f"avm1/{fixture['name']} swf={fixture['swf_version']} {unit}={fixture['iterations']}{mark}")
        for fixture in deferred:
            print(f"SKIP avm1/{fixture['name']}: {fixture['reason']}")
        print(f"{len(ready)} runnable; {len(deferred)} need adapter support")
        return 0

    run_id = dt.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    run_dir = REPORT_ROOT / run_id
    run_dir.mkdir(parents=True, exist_ok=True)
    selected = {"nsr": {"nsr"}, "ruffle": {"ruffle"}, "adobe": {"adobe"},
                "duel": {"nsr", "ruffle"}, "triple": {"adobe", "ruffle", "nsr"}}[args.runner]
    if args.action_trace and "adobe" not in selected:
        print("--action-trace requires --runner adobe or --runner triple so Adobe can baseline the instrumented trace",
              file=sys.stderr)
        return 2
    try:
        ruffle_harness = find_ruffle_harness() if "ruffle" in selected else None
    except RuntimeError as error:
        print(error, file=sys.stderr)
        return 2

    rows = []
    for fixture in ready:
        item_dir = run_dir / fixture["name"]
        scratch_root = item_dir / "ruffle-root"
        assertions_path = fixture["emitted_assertions"]
        if not assertions_path.is_file():
            print(f"Missing emitted Ruffle assertions: {assertions_path}", file=sys.stderr)
            print("Run python3 tests/make_fixtures.py && python3 tests/emit_assertions.py first",
                  file=sys.stderr)
            return 2
        emitted = json.loads(assertions_path.read_text())
        source_hash = hashlib.sha256(fixture["swf"].read_bytes()).hexdigest()
        if source_hash != emitted.get("source_swf_sha256"):
            print(f"Stale Ruffle assertion input: {assertions_path}", file=sys.stderr)
            return 2
        toml_hash = hashlib.sha256(fixture["toml"].read_bytes()).hexdigest()
        if toml_hash != emitted.get("source_test_toml_sha256"):
            print(f"Stale Ruffle fixture metadata: {assertions_path}", file=sys.stderr)
            return 2
        expected_hash = hashlib.sha256(fixture["expected"].read_bytes()).hexdigest()
        if expected_hash != emitted.get("expected_trace_sha256"):
            print(f"Stale Ruffle expected trace: {assertions_path}", file=sys.stderr)
            return 2
        generated_swf = fixture["generated_path"] / fixture["swf"].relative_to(fixture["path"])
        if not generated_swf.is_file() or hashlib.sha256(generated_swf.read_bytes()).hexdigest() != source_hash:
            print(f"Stale or missing generated Ruffle SWF: {generated_swf}", file=sys.stderr)
            return 2
        fixture["action_trace_markers"] = []
        adobe_version = int(fixture["options"].get("player_options", {}).get("version", 32))
        trace_instrumented = (args.action_trace and "adobe" in selected and
                              adobe_version in flash_versions())
        target = scratch_fixture(fixture, scratch_root, trace_instrumented)
        checked_expected = emitted["expected_trace"]
        adobe_output = None
        adobe_capture_succeeded = False
        ruffle_status = "NOT_RUN"
        nsr_status = "NOT_RUN"
        adobe_status = "NOT_RUN"
        details = {}

        if "adobe" in selected:
            adobe_capture_status, adobe_output = run_adobe(fixture, target, scratch_root)
            if adobe_capture_status == "CAPTURED":
                adobe_capture_succeeded = True
                adobe_status, adobe_detail = compare(
                    checked_expected, without_action_trace_markers(adobe_output))
                details["adobe"] = adobe_detail
                (item_dir / "adobe.trace.txt").write_text(adobe_output)
            else:
                adobe_status = adobe_capture_status
                details["adobe"] = adobe_output
                if trace_instrumented:
                    fixture["action_trace_markers"] = []
                    target = scratch_fixture(fixture, scratch_root, False)
        # Every engine sees identical baseline bytes. Prefer this run's isolated
        # Adobe capture when available; preserve and separately compare the
        # checked-in Flash trace so player-version or harness drift is explicit.
        live_adobe_baseline = "adobe" in selected and adobe_capture_succeeded
        expected = adobe_output if live_adobe_baseline else checked_expected
        baseline_source = "live Adobe debugger" if live_adobe_baseline else "checked Flash output.txt"
        if "ruffle" in selected:
            # Make the exact same Adobe trace the independent runner's baseline.
            output_path = target / str(fixture["options"].get("output_path", "output.txt")).lstrip("/")
            output_path.parent.mkdir(parents=True, exist_ok=True)
            output_path.write_text(expected)
            ruffle_status, ruffle_detail = run_ruffle(
                fixture, ruffle_harness, scratch_root, item_dir / "ruffle.log")
            details["ruffle"] = ("pass" if ruffle_status == "PASS" else
                                 f"first difference {first_divergence_line(ruffle_detail)}")
        if "nsr" in selected:
            nsr_fixture = dict(fixture)
            nsr_fixture["swf"] = target / fixture["swf"].relative_to(fixture["path"])
            try:
                nsr_status, nsr_output = run_nsr(nsr_fixture, item_dir / "nsr.log")
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
                nsr_status, nsr_output = "ERROR", str(error)
            if nsr_status == "OK":
                nsr_status, details["nsr"] = compare(expected, nsr_output)
                (item_dir / "nsr.trace.txt").write_text(nsr_output)
                if nsr_status == "PASS" and nsr_fixture.get("worker_playable") is False:
                    nsr_status = "UNSUPPORTED"
                    details["nsr"] = "trace matched but NSR reported the movie as unplayable"
            else:
                details["nsr"] = nsr_output

        # The copied TOML clears Ruffle's known-failure override, so this status
        # is an actual comparison to Adobe output rather than Ruffle's alternate
        # output.ruffle.txt baseline.
        ruffle_red = ruffle_status == "RED"
        rows.append({"fixture": fixture["name"], "swf_version": fixture["swf_version"],
                     "ruffle_known_failure": fixture["known_failure"],
                     "player_version": int(fixture["options"].get("player_options", {}).get("version", 32)),
                     "adobe": adobe_status, "ruffle": ruffle_status, "nsr": nsr_status,
                     "nsr_playable": nsr_fixture.get("worker_playable") if "nsr" in selected else None,
                     "baseline_source": baseline_source,
                     "action_trace_markers": fixture.get("action_trace_markers", []),
                     "action_trace_requested": args.action_trace,
                     "action_trace_instrumented": bool(fixture.get("action_trace_markers")),
                     "ruffle_red_review": ruffle_red,
                     "first_divergence": {engine: detail for engine, detail in details.items()
                                           if "line " in str(detail)},
                     "details": details})
    rows.sort(key=lambda row: (row["ruffle_red_review"], row["swf_version"] or 0, row["fixture"]))
    for row in rows:
        marker = " [RUFFLE-RED REVIEW]" if row["ruffle_red_review"] else ""
        print(f"{row['fixture']}: Adobe={row['adobe']} Ruffle={row['ruffle']} NSR={row['nsr']}{marker}")
    if "nsr" in selected:
        for version in sorted({row["swf_version"] for row in rows}, key=lambda v: v or 0):
            statuses = [row["nsr"] for row in rows if row["swf_version"] == version]
            print(f"SWF {version}: NSR passed {statuses.count('PASS')}/{len(statuses)}")
    groups = {}
    for row in rows:
        for engine, location in row["first_divergence"].items():
            groups.setdefault(f"{engine}: {location}", []).append(row["fixture"])
    report = {"runner": args.runner, "run_dir": str(run_dir), "results": rows,
              "first_divergence_groups": groups, "deferred": deferred}
    (run_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"report: {run_dir / 'report.json'}")
    print("Ruffle-red / known-failure fixtures are listed last in report.json and need Adobe review.")
    return 1 if "nsr" in selected and any(row["nsr"] != "PASS" for row in rows) else 0


if __name__ == "__main__":
    sys.exit(main())
