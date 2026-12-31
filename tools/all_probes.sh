#!/bin/bash
# Every probe that takes a --seed, once with a new one: about 15 minutes on two
# cores. For changes in paths that many queries share, before they are pushed:
# the gate runs fewer rounds, and has let through what the next one's seeds found.
#   tools/all_probes.sh [SEED, default from the clock] [BIN, default ./minidb]
# Prints a line per probe that fails; its output is in /tmp/all_probes/NAME.
# Left out: those that need a whole machine (times, crashes, full disks, very
# large tables) or several programs.
cd "$(dirname "$0")/.." || exit 1
seed=${1:-$(($(date +%s) % 1000000))}
bin=${2:-./minidb}
out=/tmp/all_probes
mkdir -p "$out"
one() {
    n=$(basename "$1" .py)
    case $n in probe_crash*|probe_disk_full|probe_vec_huge|probe_procs|probe_server*|probe_txn_big|probe_commit_groups|probe_embed*|probe_slow|probe_cold_kept|probe_first_use) exit 0;; esac
    [ "$3" != ./minidb ] && [ "$n" = probe_distinct_calls ] && exit 0 # (few_rows.sh: copies of expressions from 4 rows on, which the order of large tables is for)
    grep -qE -- "--seed|probe_options" "$1" || exit 0
    args=(--seed "$2")
    grep -qE -- "--bin|probe_options" "$1" && args+=(--bin "$3")
    if timeout 600 python3 "$1" "${args[@]}" > "$4/$n" 2>&1; then
        echo "ok   $n: $(tail -n 1 "$4/$n" | cut -c1-120)" > "$4/$n.ok"
    else
        echo "FAIL $n --seed $2: $(tail -n 1 "$4/$n" | cut -c1-200)"
    fi
}
export -f one
rm -f "$out"/*
fails=$(ls tools/probe_*.py | xargs -P "$(nproc)" -I{} bash -c 'one "$@"' _ {} "$seed" "$bin" "$out")
[ -z "$fails" ] || echo "$fails"
echo "all_probes: seed $seed, $(ls "$out"/*.ok 2>/dev/null | wc -l) ok, $(printf '%s' "$fails" | grep -c '^FAIL') failed"
[ -z "$fails" ]
