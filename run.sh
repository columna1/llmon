#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
make --silent
if (($#)); then
    exec ./build/llmon "$@"
fi
exec python3 launcher.py
