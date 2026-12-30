#!/bin/bash
# Every probe that takes a --seed and a --bin, for so many seconds each, with a build whose limits are
# those of tools/few_rows.sh, under valgrind: values that were never written (rows read by another
# table's columns, say), which the checking build does not see. Prints the probes with reports and where
# these come from; the reports stay in /tmp/valgrind_probes/NAME. With 60 s about an hour and a half on two cores.
#   tools/valgrind_probes.sh [SEED, default from the clock] [SECONDS, default 60] [NAME …, without probe_]
cd "$(dirname "$0")/.." || exit 1
seed=${1:-$(($(date +%s) % 1000000))}
long=${2:-60}
shift 2
names=$*
command -v valgrind > /dev/null || { echo "no valgrind here"; exit 2; }
out=/tmp/valgrind_probes
mkdir -p "$out"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/o"
# (valgrind does not know AVX-512)
ls src/*.c | xargs -P "$(nproc)" -I{} sh -c \
    'gcc -std=c17 -D_GNU_SOURCE -DFROM_FEW_ROWS -DCOLIDX_EAGER=4 -DXVALS_EAGER=4 -DSUB_GROUPS_ROWS=2 -DSPARE_MIN_ROWS=4 -DROW_PIECE=4 -DCLUSTER_ROWS=16 -O1 -g -Isrc -c -o "$0/$(basename "$1" .c).o" "$1"' "$tmp/o" {}
gcc -o "$tmp/minidb" "$tmp"/o/*.o -lm -lpthread || exit 1
one() { # FILE SEED SECONDS TMP OUT
    n=$(basename "$1" .py)
    case $n in probe_crash*|probe_disk_full|probe_vec_huge|probe_procs|probe_server*|probe_txn_big|probe_commit_groups|probe_embed*|probe_slow|probe_cold_kept|probe_first_use|probe_memory*) exit 0;; esac
    grep -qE -- "--seed|probe_options" "$1" && grep -qE -- "--bin|probe_options" "$1" || exit 0
    mkdir -p "$5/$n"
    find "$5/$n" -type f -delete
    printf '#!/bin/sh\nexec valgrind -q --track-origins=yes --log-file=%s/%s/%%p.log %s/minidb "$@"\n' "$5" "$n" "$4" > "$4/$n.sh"
    chmod +x "$4/$n.sh"
    timeout "$3" python3 "$1" --seed "$2" --bin "$4/$n.sh" > "$5/$n/out" 2>&1
    find "$5/$n" -name '*.log' -size 0 -delete
    ls "$5/$n"/*.log > /dev/null 2>&1 || exit 0
    echo "$n: $(cat "$5/$n"/*.log | grep -A1 'ninit\|Invalid' | grep ' at ' | sed 's/.*: //' | sort | uniq -c | sort -rn | head -n 4 | tr -s ' \n' ' ')"
}
export -f one
list=$([ -n "$names" ] && printf 'tools/probe_%s.py\n' $names || ls tools/probe_*.py)
found=$(echo "$list" | xargs -P "$(nproc)" -I{} bash -c 'one "$@"' _ {} "$seed" "$long" "$tmp" "$out")
[ -z "$found" ] || echo "$found"
echo "valgrind_probes: seed $seed, $([ -z "$found" ] && echo "no reports" || echo "$(echo "$found" | wc -l) probes with reports")"
[ -z "$found" ]
