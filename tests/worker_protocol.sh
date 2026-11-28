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
    '{"command":"negotiate","frames":"png-binary"}' \
    '{"command":"input","event":"key:A","pressed":true}' \
    '{"command":"input","event":"mouse","x":12.5,"y":7.25,"pressed":true,"modifiers":5}' \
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
run_worker "$fixture" >"$output" 2>&1
run_worker "$manifest" >>"$output" 2>&1
grep -q '"type":"ready"' "$output"
grep -q '"capability":"interactive"' "$output"
grep -q '"compilationPlan":true' "$output"
grep -q '"assetSource":"' "$output"
grep -q '"type":"input-accepted"' "$output"
[ "$(grep -c 'pointer mouseDown at=12.500000,7.250000' "$output")" -eq 2 ]
grep -q '"type":"focus"' "$output"
grep -q '"type":"resized"' "$output"
grep -q '"type":"frame"' "$output"
[ "$(grep -c '"type":"frame"' "$output")" -eq 6 ]
grep -q '"simulationFrameSequence":"' "$output"
grep -q '"tick":"3"' "$output"
grep -q '"type":"error"' "$output"
[ "$(grep -c '"type":"bye"' "$output")" -eq 2 ]
[ "$(grep -c '"type":"ready"' "$output")" -eq 2 ]
