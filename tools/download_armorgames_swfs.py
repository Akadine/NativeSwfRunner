#!/usr/bin/env python3
"""Download the ArmorGames SWF archive one file at a time.

The script uses only the Python standard library. Downloads are written to a
temporary .part file and resumed on a later run when the server supports HTTP
range requests. Existing complete files are skipped.
"""

from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import quote
from urllib.request import Request, urlopen


ITEM = "armorgames"
METADATA_URL = f"https://archive.org/metadata/{ITEM}"
DOWNLOAD_ROOT = f"https://archive.org/download/{ITEM}/"
CHUNK_SIZE = 1024 * 1024


def metadata() -> list[dict]:
    request = Request(METADATA_URL, headers={"User-Agent": "NativeSwfRunner archive downloader"})
    with urlopen(request, timeout=60) as response:
        document = json.load(response)
    result = []
    for entry in document.get("files", []):
        name = entry.get("name", "")
        if name.lower().endswith(".swf") and "/" not in name and "\\" not in name:
            result.append(entry)
    return sorted(result, key=lambda entry: entry["name"].lower())


def download(entry: dict, destination: Path, retries: int) -> str:
    name = entry["name"]
    target = destination / Path(name).name
    partial = target.with_name(target.name + ".part")
    expected = int(entry.get("size", 0) or 0)
    if target.exists() and (not expected or target.stat().st_size == expected):
        return "skip"
    offset = partial.stat().st_size if partial.exists() else 0
    url = DOWNLOAD_ROOT + quote(name, safe="")
    for attempt in range(retries + 1):
        try:
            headers = {"User-Agent": "NativeSwfRunner archive downloader"}
            if offset:
                headers["Range"] = f"bytes={offset}-"
            request = Request(url, headers=headers)
            with urlopen(request, timeout=120) as response:
                # A server may ignore Range and return the full file.
                if offset and response.status != 206:
                    offset = 0
                    partial.unlink(missing_ok=True)
                mode = "ab" if offset else "wb"
                with partial.open(mode) as output:
                    while True:
                        block = response.read(CHUNK_SIZE)
                        if not block:
                            break
                        output.write(block)
                        output.flush()
                offset = partial.stat().st_size
            if expected and offset != expected:
                raise RuntimeError(f"size mismatch: got {offset}, expected {expected}")
            partial.replace(target)
            return "downloaded"
        except (HTTPError, URLError, OSError, RuntimeError) as error:
            if attempt >= retries:
                print(f"FAILED {name}: {error}", file=sys.stderr)
                return "failed"
            wait = min(60, 2 ** attempt)
            print(f"retrying {name} in {wait}s: {error}", file=sys.stderr)
            time.sleep(wait)
            offset = partial.stat().st_size if partial.exists() else 0
    return "failed"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--destination", type=Path, default=Path("SWF GAMES") / "Armor Games",
                        help="directory for downloaded SWFs (default: SWF GAMES/Armor Games)")
    parser.add_argument("--delay", type=float, default=0.25,
                        help="seconds between files (default: 0.25)")
    parser.add_argument("--retries", type=int, default=4,
                        help="retries per file (default: 4)")
    parser.add_argument("--limit", type=int, default=0,
                        help="download at most this many files; 0 means all")
    parser.add_argument("--dry-run", action="store_true", help="list files without downloading")
    args = parser.parse_args()
    if args.delay < 0 or args.retries < 0 or args.limit < 0:
        parser.error("delay, retries, and limit must be non-negative")

    entries = metadata()
    if args.limit:
        entries = entries[:args.limit]
    print(f"Found {len(entries)} SWF files")
    if args.dry_run:
        for entry in entries:
            print(entry["name"])
        return 0

    args.destination.mkdir(parents=True, exist_ok=True)
    counts = {"downloaded": 0, "skip": 0, "failed": 0}
    for index, entry in enumerate(entries, 1):
        name = entry["name"]
        print(f"[{index}/{len(entries)}] {name}", flush=True)
        result = download(entry, args.destination, args.retries)
        counts[result] += 1
        if result != "failed":
            time.sleep(args.delay)
    print("Finished: " + ", ".join(f"{key}={value}" for key, value in counts.items()))
    return 1 if counts["failed"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
