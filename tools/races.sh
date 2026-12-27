#!/bin/sh
# Race detection: the build with -fsanitize=thread serves many clients that
# read the same new state at once (tools/probe_server_reads.py) and that write,
# while another process does (tools/probe_server.py). 2 to 3 minutes; part of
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
[ $bad = 0 ] && echo "races: seed $seed, none" || { echo "races: seed $seed, see /tmp/races.out:"; grep -A8 "WARNING: Thread" /tmp/races.out | cut -c1-120 | head -20; }
exit $bad
