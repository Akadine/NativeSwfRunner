#!/usr/bin/env python3
"""Scan an external SWF corpus without copying its files into the repository."""

from __future__ import annotations

import argparse
import csv
import json
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path


NATIVE_RE = re.compile(r"Native methods: (\d+) / interpreted (\d+) / rejected (\d+)")
PARSABLE_RE = re.compile(r"^Parsable: (yes|no)$", re.MULTILINE)
CAPABILITY_RE = re.compile(r"^Capability: ([a-z-]+)$", re.MULTILINE)
SWF_RE = re.compile(r"^SWF (\d+) · (\d+) × (\d+) · ([0-9.]+) FPS$", re.MULTILINE)
FIRST_OPCODE_RE = re.compile(r"^First opcode lookup: ([0-9]+(?:\.[0-9]+)?) ms$", re.MULTILINE)


def inspect(path: Path, runner: Path, timeout: float) -> dict[str, object]:
    try:
        completed = subprocess.run(
            [str(runner), "--inspect", str(path)],
            capture_output=True,
            text=True,
            errors="replace",
            timeout=timeout,
            env={**os.environ, "QT_QPA_PLATFORM": "offscreen"},
            check=False,
        )
    except subprocess.TimeoutExpired as exc:
        return {
            "path": str(path),
            "status": "timeout",
            "parsable": "unknown",
            "returncode": None,
            "diagnostics": str(exc),
        }
    except OSError as exc:
        return {
            "path": str(path),
            "status": "inspect-error",
            "parsable": "unknown",
            "returncode": None,
            "diagnostics": str(exc),
        }

    output = (completed.stdout + completed.stderr).strip()
    parse_result = PARSABLE_RE.search(output)
    capability = CAPABILITY_RE.search(output)
    native = NATIVE_RE.search(output)
    movie = SWF_RE.search(output)
    first_opcode = FIRST_OPCODE_RE.search(output)
    if not parse_result:
        status = "inspect-error"
        parsable = "unknown"
    elif parse_result.group(1) == "yes":
        status = "parsable"
        parsable = "yes"
    else:
        status = "not-parsable"
        parsable = "no"

    result: dict[str, object] = {
        "path": str(path),
        "status": status,
        "parsable": parsable,
        "returncode": completed.returncode,
        "diagnostics": output,
    }
    if movie:
        result["version"] = int(movie.group(1))
        result["width"] = int(movie.group(2))
        result["height"] = int(movie.group(3))
        result["fps"] = float(movie.group(4))
    if native:
        result["native"] = int(native.group(1))
        result["interpreted"] = int(native.group(2))
        result["rejected"] = int(native.group(3))
    if capability:
        result["capability"] = capability.group(1)
    if first_opcode:
        result["first_opcode_ms"] = float(first_opcode.group(1))
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="external directory containing SWFs")
    parser.add_argument("--runner", type=Path, default=Path("build/native-swf-runner"))
    parser.add_argument("--timeout", type=float, default=5.0,
                        help="per-SWF inspection timeout in seconds (default: 5)")
    parser.add_argument("--jobs", type=int, default=4, help="parallel inspections (default: 4)")
    parser.add_argument("--exclude-avm2-titles", action="store_true",
                        help="exclude SWFs beneath the designated AVM2-title archive directories")
    parser.add_argument("--format", choices=("tsv", "json"), default="tsv")
    parser.add_argument("--output", type=Path, help="write the report here instead of stdout")
    args = parser.parse_args()

    if not args.root.is_dir():
        parser.error(f"corpus directory does not exist: {args.root}")
    if not args.runner.is_file():
        parser.error(f"runner executable does not exist: {args.runner}")
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    excluded_avm2_title_directories = {
        "bubble tanks",
        "armor games",
        "100 latest-swf-games_dec-2011(387mb)",
    }

    def included_swf(path: Path) -> bool:
        if not path.is_file() or path.suffix.lower() != ".swf":
            return False
        if not args.exclude_avm2_titles:
            return True
        if args.root.name.casefold() in excluded_avm2_title_directories:
            return False
        relative_directories = path.relative_to(args.root).parts[:-1]
        return not any(part.casefold() in excluded_avm2_title_directories
                       for part in relative_directories)

    files = sorted(path for path in args.root.rglob("*") if included_swf(path))
    total = len(files)
    # JSON reports retain first-opcode timings. Reusing them on a later scan
    # gives each known SWF its own load budget instead of paying the global
    # worst-case timeout for every file.
    timing_cache: dict[str, float] = {}
    if args.output and args.output.is_file() and args.output.suffix.lower() == ".json":
        try:
            cached = json.loads(args.output.read_text(encoding="utf-8"))
            if isinstance(cached, list):
                for row in cached:
                    if isinstance(row, dict) and isinstance(row.get("first_opcode_ms"), (int, float)):
                        timing_cache[str(row.get("path", ""))] = float(row["first_opcode_ms"])
        except (OSError, ValueError, TypeError):
            pass

    def timeout_for(path: Path) -> float:
        measured = timing_cache.get(str(path))
        if measured is None:
            return args.timeout
        # One measured second of headroom, with a small floor for very fast
        # fixtures. This is intentionally per-SWF so fast files do not wait
        # behind the slowest item in a large archive.
        return max(0.25, measured / 1000.0 + 1.0)

    rows_by_path: dict[str, dict[str, object]] = {}
    completed = 0
    counts: dict[str, int] = {}

    def show_progress() -> None:
        width = 40
        ratio = completed / total if total else 1.0
        filled = min(width, int(ratio * width))
        bar = "#" * filled + "-" * (width - filled)
        summary = " ".join(f"{key}={counts[key]}" for key in
                           ("parsable", "not-parsable", "inspect-error", "timeout")
                           if counts.get(key, 0))
        sys.stdout.write(f"\rArchive scan [{bar}] {completed}/{total}"
                         + (f" {summary}" if summary else ""))
        sys.stdout.flush()

    show_progress()

    def record(row: dict[str, object], path: Path) -> None:
        """Store a result and keep the live status counters consistent."""
        nonlocal completed
        key = str(path)
        previous = rows_by_path.get(key)
        if previous is not None:
            old_status = str(previous.get("status", "inspect-error"))
            counts[old_status] = max(0, counts.get(old_status, 0) - 1)
        else:
            completed += 1
        rows_by_path[key] = row
        status = str(row.get("status", "inspect-error"))
        counts[status] = counts.get(status, 0) + 1

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending = {pool.submit(inspect, path, args.runner, timeout_for(path)): path for path in files}
        for future in as_completed(pending):
            row = future.result()
            record(row, pending[future])
            show_progress()

    # A successful large SWF gives us an empirical load-to-first-opcode
    # bound. Give timed-out files one additional second beyond that bound on
    # a single retry pass, while never reducing the caller's timeout floor.
    observed = [
        float(row["first_opcode_ms"])
        for row in rows_by_path.values()
        if row.get("status") != "timeout" and "first_opcode_ms" in row
    ]
    if observed:
        max_first_opcode_ms = max(observed)
        retry_timeout = max(args.timeout, max_first_opcode_ms / 1000.0 + 1.0)
        timed_out = [path for path in files if rows_by_path[str(path)].get("status") == "timeout"]
        if timed_out and retry_timeout > args.timeout:
            sys.stdout.write(
                f"\nRetrying {len(timed_out)} timed-out SWFs with "
                f"{retry_timeout:.3f}s timeout (max first opcode "
                f"{max_first_opcode_ms:.1f}ms + 1s)\n"
            )
            sys.stdout.flush()
            with ThreadPoolExecutor(max_workers=args.jobs) as pool:
                pending = {
                    pool.submit(inspect, path, args.runner, max(timeout_for(path), retry_timeout)): path
                    for path in timed_out
                }
                for future in as_completed(pending):
                    row = future.result()
                    record(row, pending[future])
                    show_progress()
        sys.stdout.write(
            f"\nObserved first-opcode maximum: {max_first_opcode_ms:.1f}ms; "
            f"per-SWF timeout budget: {retry_timeout:.3f}s\n"
        )
    sys.stdout.write("\n")
    rows = [rows_by_path[str(path)] for path in files]
    if args.format == "json":
        rendered = json.dumps(rows, indent=2) + "\n"
    else:
        fields = [
            "path",
            "status",
            "parsable",
            "returncode",
            "version",
            "width",
            "height",
            "fps",
            "native",
            "interpreted",
            "rejected",
            "capability",
            "first_opcode_ms",
        ]
        # DictWriter expects a file-like object; use a tiny adapter to keep the
        # report dependency-free and preserve tabs/newlines in diagnostics-free rows.
        class Buffer:
            def __init__(self) -> None:
                self.parts: list[str] = []

            def write(self, value: str) -> int:
                self.parts.append(value)
                return len(value)

        buffer = Buffer()
        writer = csv.DictWriter(buffer, fieldnames=fields, delimiter="\t", lineterminator="\n")
        writer.writeheader()
        for row in rows:
            writer.writerow({field: row.get(field, "") for field in fields})
        rendered = "".join(buffer.parts)

    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(rendered, encoding="utf-8")
    else:
        sys.stdout.write(rendered)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
