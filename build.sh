#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
distrobox enter fedora -- cmake -S "$project_dir" -B "$project_dir/build" -G Ninja -DCMAKE_BUILD_TYPE=Release
distrobox enter fedora -- cmake --build "$project_dir/build" -j4
distrobox enter fedora -- ctest --test-dir "$project_dir/build" --output-on-failure
