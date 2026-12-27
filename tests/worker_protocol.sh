#!/bin/sh
set -eu
runner=$1
fixture=$2
output=$(mktemp)
manifest_dir=$(mktemp -d)
manifest="$manifest_dir/game.nsr-run"
trap 'rm -f "$output"; rm -rf "$manifest_dir"' EXIT
QT_QPA_PLATFORM=offscreen "$runner" --make-runnable "$fixture" "$manifest" >/dev/null
run_worker() {
  printf '%s\n' \
    "{\"command\":\"negotiate\",\"frames\":\"$2\"}" \
    '{"command":"input","event":"key:A","pressed":true}' \
    '{"command":"input","event":"mouse","x":12.5,"y":7.25,"pressed":true,"modifiers":5}' \
    '{"command":"input","event":"mouse","x":12.5,"y":7.25,"pressed":false,"physicalPixels":true}' \
    '{"command":"resize","width":800,"height":600}' \
    '{"command":"focus","focused":false}' \
    '{"command":"focus","focused":true}' \
    '{"command":"tick","seconds":0.01}' \
    '{"command":"render"}' \
    '{"command":"tick","seconds":0.01,"speed":10}' \
    '{"command":"render"}' \
    '{"command":"unknown-command"}' \
    '{"command":"quit"}' |
    NSR_TRACE_INPUT=1 QT_QPA_PLATFORM=offscreen "$runner" --worker "$1"
}
run_worker "$fixture" png-binary >"$output" 2>&1
run_worker "$manifest" png-binary >>"$output" 2>&1
run_worker "$fixture" raw-rgba8888 >>"$output" 2>&1
grep -q '"type":"ready"' "$output"
grep -q '"capability":"interactive"' "$output"
grep -q '"compilationPlan":true' "$output"
grep -q '"assetSource":"' "$output"
grep -q '"type":"input-accepted"' "$output"
# Release builds compile out the debug input trace; when available, assert both
# the logical-to-physical conversion and the GUI physical-pixel bypass.
if grep -q 'pointer mouseDown' "$output"; then
  [ "$(grep -c 'pointer mouseDown at=28.125000,16.312500' "$output")" -eq 3 ]
  [ "$(grep -c 'pointer mouseUp at=12.500000,7.250000' "$output")" -eq 3 ]
fi
grep -q '"type":"focus"' "$output"
grep -q '"type":"resized"' "$output"
grep -q '"type":"frame"' "$output"
[ "$(grep -c '"pointerButtonTarget":' "$output")" -eq 9 ]
[ "$(grep -c '"type":"frame"' "$output")" -eq 9 ]
grep -q '"simulationFrameSequence":"' "$output"
# The worker reports ticks on the reference's 1-based clock, so the second tick of
# this session (one frame, then three more at speed 10) answers 4, not the 3 the
# old 0-based clock gave.
grep -q '"tick":"4"' "$output"
grep -q '"type":"error"' "$output"
[ "$(grep -c '"type":"bye"' "$output")" -eq 3 ]
[ "$(grep -c '"type":"ready"' "$output")" -eq 3 ]
python3 - "$output" <<'PY'
import json
import sys

blob = open(sys.argv[1], "rb").read()
position = 0
pending = None
raw_frames = 0
png_frames = 0
while position < len(blob):
    newline = blob.find(b"\n", position)
    if newline < 0:
        break
    line = blob[position:newline]
    position = newline + 1
    if line.startswith(b"@FRAME "):
        size = int(line.split()[1])
        payload = blob[position:position + size]
        position += size
        assert pending is not None
        if pending.get("format") == "raw-rgba8888":
            raw_frames += 1
            assert size == pending["width"] * pending["height"] * 4
        else:
            png_frames += 1
            assert payload.startswith(b"\x89PNG\r\n\x1a\n")
        pending = None
    elif line.startswith(b"{"):
        message = json.loads(line)
        if message.get("type") == "frame":
            assert isinstance(message.get("pointerButtonTarget"), int)
            pending = message
assert raw_frames == 3
assert png_frames == 6
PY
