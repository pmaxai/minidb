#!/bin/bash
# Builds programs in which what is done for large tables only (reading them
# in part, indexes stored in the file, loops of joins by the real sizes)
# starts at 40 rows or fewer, and runs the tests with many processes and
# connections on them.
#   tools/small_limits.sh [SECONDS per test, default 15]
set -eo pipefail
cd "$(dirname "$0")/.."
secs=${1:-15}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
build() { # NAME FLAGS
    mkdir "$tmp/o"
    ls src/*.c | xargs -P "$(nproc)" -I{} sh -c \
        'gcc -std=c17 -D_GNU_SOURCE -DLARGE_TABLE_ROWS=40 -DCLUSTER_ROWS=200 -DOWN_ROWS=4 -DCOLIDX_EAGER=20 -DXVALS_EAGER=20 -DSUB_GROUPS_ROWS=4 -DNOTES_ROWS=4 -DROW_PIECE=4 -DSPARE_MIN_ROWS=20 -Isrc '"$2"' -c -o "$0/$(basename "$1" .c).o" "$1"' "$tmp/o" {}
    gcc $2 -o "$tmp/$1" "$tmp"/o/*.o -lm -lpthread
    rm -r "$tmp/o"
}
build fast "-O2 -march=native"
build check "-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all"
build threads "-U_FORTIFY_SOURCE -O1 -g -fsanitize=thread"
rounds=$((secs * 2))
for b in fast check; do
    echo "== $b"
    MINIDB_BIN="$tmp/$b" python3 tests/run.py --bin "$PWD/tools/procs_shell.py" --quick > "$tmp/run.log" 2>&1 || { # (the check build is too slow for one time limit of stage 15)
        keep=$(mktemp /tmp/small_limits_fail.XXXXXX)
        cp /tmp/minidb-tests/last-run.log "$keep" # (a failure that comes now and then would be lost)
        echo "failures: $keep"
    }
    tail -n 2 "$tmp/run.log"
    for p in "norowid --rows 60" "norowid --rows 300" "triggers" "fkeys" "fkeys --triggers" "upsert"; do # (each statement in a process of its own, against sqlite3)
        MINIDB_BIN="$tmp/$b" python3 tools/probe_${p%% *}.py $(echo "$p " | cut -d" " -f2-) --bin "$PWD/tools/procs_shell.py" --file --plain --rounds "$secs" --seed "$RANDOM" | tail -n 3
    done
    python3 tools/probe_procs.py --bin "$tmp/$b" --rounds "$rounds" --seed "$secs" | tail -n 3
    python3 tools/probe_server.py --bin "$tmp/$b" --clients 8 --seconds "$secs" | tail -n 3
    python3 tools/probe_vec_cold.py --bin "$tmp/$b" --rounds "$secs" --seed 77 | tail -n 3
    python3 tools/probe_cold_write.py --bin "$tmp/$b" --rounds "$secs" --seed 77 | tail -n 3
    python3 tools/probe_fts_change.py --file --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_join_filters.py --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_index_tail.py --bin "$tmp/$b" --rounds "$rounds" --rows 400 --seed "$secs" | tail -n 3
    python3 tools/probe_index_pick.py --bin "$tmp/$b" --rounds "$rounds" --seed "$secs" | tail -n 3
    python3 tools/probe_index_values.py --bin "$tmp/$b" --rounds "$rounds" --seed "$secs" | tail -n 3
    python3 tools/probe_index_pick.py --file --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_index_values.py --file --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_sub_groups.py --rows 100 --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_join_groups.py --rows 300 --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_cold_ends.py --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_index_alter.py --bin "$tmp/$b" --rounds "$secs" --seed "$secs" | tail -n 3
    python3 tools/probe_changes.py --bin "$tmp/$b" --rows 400 --steps "$((secs * 40))" --seed "$secs" | tail -n 3
done
echo "== threads"
for seed in 5 $RANDOM $RANDOM; do # (races show now and then: other seeds each time)
    echo "seed $seed"
    python3 tools/probe_server.py --bin "$tmp/threads" --clients 12 --seconds "$((secs * 2))" --seed "$seed" > "$tmp/run.log" 2>&1 || {
        keep=$(mktemp /tmp/small_limits_threads.XXXXXX)
        cp "$tmp/run.log" "$keep"
        echo "reports: $keep"
    }
    { grep -h "^SUMMARY" "$tmp/run.log" || true; } | sort | uniq -c
    tail -n 1 "$tmp/run.log" | cut -c 1-200
done
