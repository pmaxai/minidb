#!/bin/sh
# Area statements: everything that compares the methods parallel, ahead and batched with serial, for the builds
# that exist (./minidb, ./minidb-check, ./minidb-threads). Exits 1 at the first difference.
#   tools/statements_check.sh [--quick]
cd "$(dirname "$0")/.." || exit 2
seeds=40; [ "$1" = "--quick" ] && seeds=8
for bin in ./minidb ./minidb-check ./minidb-threads; do
    [ -x "$bin" ] || { echo "(no $bin: skipped)"; continue; }
    n=$seeds; [ "$bin" = ./minidb ] || n=$((seeds / 4))
    echo "== $bin"
    python3 tools/statements_diff.py --bin "$bin" || exit 1
    python3 tools/statements_stress.py --bin "$bin" --seeds "$n" || exit 1
    [ "$bin" = ./minidb ] && { python3 tools/statements_stress.py --seeds 4 --first 500 --size 30000 || exit 1; }
    python3 tools/statements_procs.py --bin "$bin" --rounds 20 || exit 1
    python3 tools/statements_ahead.py --bin "$bin" --seeds $((n / 2 + 2)) || exit 1
    python3 tools/statements_batches.py --bin "$bin" || exit 1
done
echo "statements_check: ok"
