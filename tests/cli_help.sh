#!/bin/sh
set -eu

runner=$1
for option in --help -h; do
    output=$("$runner" "$option" 2>&1)
    printf '%s\n' "$output" | grep -F 'Usage:' >/dev/null
    printf '%s\n' "$output" | grep -F -- '--benchmark movie.swf [frames]' >/dev/null
    printf '%s\n' "$output" | grep -F -- '--debug-frames frames movie.swf [render.png]' >/dev/null
    if printf '%s\n' "$output" | grep -E 'qt\.multimedia|pw\.conf' >/dev/null; then
        echo "$option initialized audio while printing help" >&2
        exit 1
    fi
done
