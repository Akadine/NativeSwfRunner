#!/bin/sh
set -eu
runner=$1
fixture=$2
output=$(mktemp)
trap 'rm -f "$output"' EXIT
run_worker() {
  printf '%s\n' \
    '{"command":"input","event":"key:A","pressed":true}' \
    '{"command":"input","event":"mouse","x":12,"y":7,"pressed":true,"modifiers":5}' \
    '{"command":"resize","width":800,"height":600}' \
    '{"command":"focus","focused":false}' \
    '{"command":"focus","focused":true}' \
    '{"command":"tick","seconds":0.01}' \
    '{"command":"unknown-command"}' \
    '{"command":"quit"}' |
    QT_QPA_PLATFORM=offscreen "$runner" --worker "$fixture"
}
run_worker >"$output"
run_worker >>"$output"
grep -q '"type":"ready"' "$output"
grep -q '"capability":"interactive"' "$output"
grep -q '"compilationPlan":true' "$output"
grep -q '"assetSource":"' "$output"
grep -q '"type":"input-accepted"' "$output"
grep -q '"type":"focus"' "$output"
grep -q '"type":"resized"' "$output"
grep -q '"type":"frame"' "$output"
grep -q '"type":"error"' "$output"
[ "$(grep -c '"type":"bye"' "$output")" -eq 2 ]
[ "$(grep -c '"type":"ready"' "$output")" -eq 2 ]
