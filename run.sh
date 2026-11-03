#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
exec distrobox enter fedora -- "$project_dir/build/native-swf-runner" "$@"
