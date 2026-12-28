#!/bin/bash
# Every probe that takes a --seed and a --bin, its queries asked again inside
# others (tools/wrap_shell.py): about 15 minutes on two cores.
#   tools/wrap_all.sh [SEED, default from the clock] [BIN, default ./minidb] [PROBE …]
# Prints the differences' first lines and how many there were; all of them,
# with a script to run each again, are in /tmp/wrap_all/.
cd "$(dirname "$0")/.." || exit 1
seed=${1:-$(($(date +%s) % 1000000))}
export MINIDB_BIN=${2:-$PWD/minidb}
shift 2
out=/tmp/wrap_all
mkdir -p "$out"
rm -f "$out"/*
one() {
    n=$(basename "$1" .py)
    case $n in probe_crash*|probe_disk_full|probe_vec_cold|probe_vec_huge|probe_vec_forms|probe_procs|probe_server*|probe_txn_big|probe_commit_groups|probe_embed*|probe_slow|probe_cold*|probe_first_use|probe_recall|probe_place|probe_fts*|probe_join_counts) exit 0;;
        probe_index_ties|probe_index_pick|probe_tie_rows|probe_row_order|probe_errors) exit 0;; esac # (about which of equal rows come first, and errors)
    case $n in probe_vec_*|probe_search_*|probe_near_caps|probe_lead_joins) export WRAP_VEC=1;; esac
    { grep -q -- "--seed" "$1" && grep -q -- "--bin" "$1"; } || grep -q probe_options "$1" || exit 0
    grep -q "Popen" "$1" && exit 0 # (they talk line by line)
    WRAP_LOG="$3/$n" timeout 900 python3 "$1" --seed "$2" --bin tools/wrap_shell.py > "$3/$n.out" 2>&1
    echo "$n: $? $(tail -n 1 "$3/$n.out" | cut -c1-100)" >> "$3/probes"
}
export -f one
if [ $# -gt 0 ]; then printf 'tools/%s.py\n' "$@"; else ls tools/probe_*.py; fi | xargs -P "$(nproc)" -I{} bash -c 'one "$@"' _ {} "$seed" "$out"
cat "$out"/probe_*[a-z] 2>/dev/null | grep '^DIFF' | cut -c1-300 | head -40
cat "$out"/*.n 2>/dev/null | awk -v s="$seed" '{a += $1; b += $2} END {printf "wrap_all: seed %s, %d questions, %d differ\n", s, a, b; exit b > 0}'
