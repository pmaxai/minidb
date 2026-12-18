#!/bin/sh
# Fuzz ./minidb-check with mutated SQL for N seconds (default 600).
cd "$(dirname "$0")/.." || exit 1
./build.sh check || exit 1
secs="${1:-600}"
[ $# -gt 0 ] && shift
exec python3 tools/fuzz.py "$secs" "$@"
