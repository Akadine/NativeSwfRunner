#!/usr/bin/env python3
"""Drive a Codex window until TODO.txt reports completion.

The script uses xdotool to let the user select a window, sends ``Continue``
once, then polls that window with tesseract OCR.  It sends another Continue
only when a fresh ``Worked`` marker appears.  The completion marker always
wins and stops the loop.

This is intentionally an X11 utility: xdotool and ImageMagick's ``import``
must be able to read the selected window.  It does not inspect or modify the
repository and has no network access.
"""

from __future__ import annotations

import argparse
import os
import shutil
import shlex
import subprocess
import sys
import tempfile
import time


DONE = "native swf runner is complete, nothing left to do."
COMMAND_PREFIX: list[str] = []


def require(command: str) -> None:
    if shutil.which(command) is None:
        packages = {"tesseract": "tesseract-ocr", "import": "imagemagick",
                    "xdotool": "xdotool"}
        package = packages.get(command, command)
        raise SystemExit(
            f"missing required command: {command}\n"
            f"Fedora: sudo dnf install {package}\n"
            f"Debian/Ubuntu: sudo apt install {package}"
        )


def run(*args: str, capture: bool = False, timeout: float | None = None) -> str:
    result = subprocess.run(
        COMMAND_PREFIX + list(args),
        check=True,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
        timeout=timeout,
    )
    return result.stdout.strip() if capture else ""


def run_checked(*args: str, capture: bool = False, timeout: float | None = None) -> str:
    try:
        return run(*args, capture=capture, timeout=timeout)
    except subprocess.CalledProcessError as error:
        detail = (error.stderr or error.stdout or "").strip()
        suffix = f": {detail}" if detail else ""
        raise SystemExit(f"command failed: {' '.join(COMMAND_PREFIX + list(args))}{suffix}")


def send_continue(window: str, dry_run: bool) -> None:
    print("sending Continue", flush=True)
    if dry_run:
        return
    run("xdotool", "windowactivate", "--sync", window)
    run("xdotool", "type", "--window", window, "--clearmodifiers", "Continue")
    run("xdotool", "key", "--window", window, "Return")


def ocr(window: str, image_path: str, tesseract_command: list[str]) -> str:
    run("import", "-window", window, "-silent", image_path)
    return run(*tesseract_command, image_path, "stdout", "--psm", "6", capture=True,
               timeout=30)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--window", help="use an existing X11 window id instead of clicking")
    parser.add_argument("--interval", type=float, default=2.0,
                        help="seconds between OCR checks (default: 2)")
    parser.add_argument("--dry-run", action="store_true",
                        help="show sends without typing into the selected window")
    parser.add_argument("--ocr-command",
                        help="OCR command when Tesseract is not on the host, e.g. 'toolbox run tesseract'")
    parser.add_argument("--container",
                        help="run xdotool, ImageMagick, and Tesseract inside this Distrobox")
    args = parser.parse_args()
    if args.interval <= 0:
        parser.error("--interval must be positive")

    global COMMAND_PREFIX
    if args.container:
        if not shutil.which("distrobox"):
            raise SystemExit("distrobox is required for --container mode")
        COMMAND_PREFIX = ["distrobox", "enter", "--no-tty", "--name", args.container, "--"]
        tesseract_command = ["tesseract"]
        print(f"using tools from Distrobox container {args.container!r}", flush=True)
    else:
        for command in ("xdotool", "import"):
            require(command)
        if shutil.which("tesseract"):
            tesseract_command = ["tesseract"]
        elif args.ocr_command:
            tesseract_command = shlex.split(args.ocr_command)
            if not tesseract_command:
                parser.error("--ocr-command must not be empty")
            print(f"using OCR command: {args.ocr_command}", flush=True)
        else:
            raise SystemExit(
                "missing required command: tesseract\n"
                "On Bazzite, install it with `rpm-ostree install tesseract` and reboot,\n"
                "or install it in Toolbox and run with --ocr-command 'toolbox run tesseract'."
            )

    if not os.environ.get("DISPLAY"):
        raise SystemExit("DISPLAY is not set; xdotool requires an X11 display (Wayland is unsupported)")
    window = args.window or run_checked("xdotool", "selectwindow", capture=True)
    if not window:
        raise SystemExit("no window selected")
    print(f"controlling X11 window {window}; press Ctrl-C to stop", flush=True)
    send_continue(window, args.dry_run)

    worked_latched = False
    with tempfile.TemporaryDirectory(prefix="codex-continue-") as directory:
        image_path = os.path.join(directory, "window.png")
        while True:
            time.sleep(args.interval)
            try:
                text = ocr(window, image_path, tesseract_command)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
                print(f"OCR failed ({error}); retrying", file=sys.stderr, flush=True)
                continue
            normalized = " ".join(text.lower().split())
            if DONE in normalized:
                print("completion marker found; stopping", flush=True)
                return 0
            worked = "worked" in normalized
            if worked and not worked_latched:
                send_continue(window, args.dry_run)
            worked_latched = worked


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        print("stopped", file=sys.stderr)
        raise SystemExit(130)
