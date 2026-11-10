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
PLAYABLE_RE = re.compile(r"^Playable: (yes|no)$", re.MULTILINE)
CAPABILITY_RE = re.compile(r"^Capability: ([a-z-]+)$", re.MULTILINE)
SWF_RE = re.compile(r"^SWF (\d+) · (\d+) × (\d+) · ([0-9.]+) FPS$", re.MULTILINE)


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
            "returncode": None,
            "diagnostics": str(exc),
        }
    except OSError as exc:
        return {
            "path": str(path),
            "status": "inspect-error",
            "returncode": None,
            "diagnostics": str(exc),
        }

    output = (completed.stdout + completed.stderr).strip()
    playable = PLAYABLE_RE.search(output)
    capability = CAPABILITY_RE.search(output)
    native = NATIVE_RE.search(output)
    movie = SWF_RE.search(output)
    if completed.returncode != 0 or not playable:
        status = "inspect-error"
    elif playable.group(1) == "yes":
        status = "playable"
    else:
        status = "timeline-only"

    result: dict[str, object] = {
        "path": str(path),
        "status": status,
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
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="external directory containing SWFs")
    parser.add_argument("--runner", type=Path, default=Path("build/native-swf-runner"))
    parser.add_argument("--timeout", type=float, default=5.0,
                        help="per-SWF inspection timeout in seconds (default: 5)")
    parser.add_argument("--jobs", type=int, default=4, help="parallel inspections (default: 4)")
    parser.add_argument("--format", choices=("tsv", "json"), default="tsv")
    parser.add_argument("--output", type=Path, help="write the report here instead of stdout")
    args = parser.parse_args()

    if not args.root.is_dir():
        parser.error(f"corpus directory does not exist: {args.root}")
    if not args.runner.is_file():
        parser.error(f"runner executable does not exist: {args.runner}")
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    files = sorted(
        path for path in args.root.rglob("*") if path.is_file() and path.suffix.lower() == ".swf"
    )
    total = len(files)
    rows_by_path: dict[str, dict[str, object]] = {}
    completed = 0
    counts: dict[str, int] = {}

    def show_progress() -> None:
        width = 40
        ratio = completed / total if total else 1.0
        filled = min(width, int(ratio * width))
        bar = "#" * filled + "-" * (width - filled)
        summary = " ".join(f"{key}={counts[key]}" for key in
                           ("playable", "timeline-only", "inspect-error", "timeout")
                           if counts.get(key, 0))
        sys.stdout.write(f"\rArchive scan [{bar}] {completed}/{total}"
                         + (f" {summary}" if summary else ""))
        sys.stdout.flush()

    show_progress()
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending = {pool.submit(inspect, path, args.runner, args.timeout): path for path in files}
        for future in as_completed(pending):
            row = future.result()
            rows_by_path[str(pending[future])] = row
            completed += 1
            status = str(row.get("status", "inspect-error"))
            counts[status] = counts.get(status, 0) + 1
            show_progress()
    sys.stdout.write("\n")
    rows = [rows_by_path[str(path)] for path in files]
    if args.format == "json":
        rendered = json.dumps(rows, indent=2) + "\n"
    else:
        fields = [
            "path",
            "status",
            "returncode",
            "version",
            "width",
            "height",
            "fps",
            "native",
            "interpreted",
            "rejected",
            "capability",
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
