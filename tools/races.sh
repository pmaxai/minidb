#!/bin/sh
# Race detection: the build with -fsanitize=thread serves many clients that
# read the same new state at once (tools/probe_server_reads.py) and that write,
# while another process does (tools/probe_server.py). 3 to 4 minutes; part of
# the gate. What it is about: what sessions share, copies of columns, lookups, lists of caches, counters in Table and Column.
#   tools/races.sh [SEED, default from the clock]
cd "$(dirname "$0")/.." || exit 1
seed=${1:-$(($(date +%s) % 100000))}
./build.sh threads > /tmp/races.build 2>&1 || { echo "races: build failed (/tmp/races.build)"; exit 1; }
bad=0
for i in 0 1 2; do
    python3 tools/probe_server_reads.py --bin ./minidb-threads --rounds 5 --seed $((seed + i)) > /tmp/races.out 2>&1 || bad=1
    tail -n 1 /tmp/races.out | cut -c1-200
    [ $bad = 0 ] || break
done
[ $bad = 0 ] && for i in 0 1; do
    python3 tools/probe_server.py --bin ./minidb-threads --seed $((seed + i)) > /tmp/races.out 2>&1 || bad=1
    tail -n 1 /tmp/races.out | cut -c1-200
    [ $bad = 0 ] || break
done
[ $bad = 0 ] && for i in 0 1; do # (statements of one session that read side by side, more expressions than a table keeps copies of)
    ./minidb-threads --json < unittests/sql/copies_put_out.sql 2> /tmp/races.out | cmp -s - unittests/sql/copies_put_out.expected && ! grep -q WARNING /tmp/races.out || bad=1
done
[ $bad = 0 ] && { # (statements side by side on a file just opened, and while another process commits)
    python3 tools/statements_open.py --bin ./minidb-threads --seed "$seed" --rounds 3 --commits 2 --rows 5000 > /tmp/races.out 2>&1 || bad=1
    tail -n 1 /tmp/races.out | cut -c1-200
}
if [ $bad = 0 ]; then # (passes through tables in the file that other threads read ahead, in small blocks, and changes after them)
    gcc -std=c17 -D_GNU_SOURCE -Isrc -U_FORTIFY_SOURCE -O1 -g -fsanitize=thread -DSTREAM_SMALL -c -o build/cold_stream_small.o src/cold_stream.c &&
        gcc -fsanitize=thread -o build/minidb-threads-small $(ls build/threads/*.o | grep -v /cold_stream.o) build/cold_stream_small.o -lm -lpthread || bad=1
    for p in "probe_cold_write.py --rounds 1 --batches 30" "probe_cold_subs.py --rounds 1 --queries 15" "probe_newest.py --rounds 1 --queries 15 --rows 5000"; do
        [ $bad = 0 ] || break
        # shellcheck disable=SC2086
        MINIDB_THREADS=4 python3 tools/$p --bin ./build/minidb-threads-small --seed "$seed" > /tmp/races.out 2>&1 || bad=1
        tail -n 1 /tmp/races.out | cut -c1-200
    done
fi
[ $bad = 0 ] && echo "races: seed $seed, none" || { echo "races: seed $seed, see /tmp/races.out:"; grep -A8 "WARNING: Thread" /tmp/races.out | cut -c1-120 | head -20; }
exit $bad
