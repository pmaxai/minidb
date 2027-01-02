#!/bin/bash
# Builds programs that do for tables of 4 rows and more what others do from
# some hundred or thousand rows on (column copies, key lookups, hash tables,
# indexes made on the way, bulk changes, notes of changes: ROWS_FROM in
# util.h), and runs the tests and the probes with their small tables on them.
# Rows keep SQLite's order (tools/small_limits.sh takes that away, too).
#   tools/few_rows.sh [--short | --probes] [SEED, default from the clock]
# --short (tools/gate.sh): only the fast program and a few probes, 2-3 minutes.
# --probes: the fast program and tools/all_probes.sh on it, 7 minutes: finds
# most of what a change to a path for large tables breaks, before the gate does.
set -o pipefail
bad=0
cd "$(dirname "$0")/.." || exit 1
short=
[ "$1" = --short ] && short=1 && shift
probes=
[ "$1" = --probes ] && probes=1 && shift
seed=${1:-$(($(date +%s) % 1000000))}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
build() { # NAME FLAGS
    mkdir "$tmp/o"
    ls src/*.c | xargs -P "$(nproc)" -I{} sh -c \
        'gcc -std=c17 -D_GNU_SOURCE -DFROM_FEW_ROWS -DCOLIDX_EAGER=4 -DXVALS_EAGER=4 -DSUB_GROUPS_ROWS=2 -DSPARE_MIN_ROWS=4 -DROW_PIECE=4 -DCLUSTER_ROWS=16 -Isrc '"$2"' -c -o "$0/$(basename "$1" .c).o" "$1"' "$tmp/o" {}
    gcc $2 -o "$tmp/$1" "$tmp"/o/*.o -lm -lpthread
    rm -r "$tmp/o"
}
if [ $probes ]; then
    build fast "-O2 -march=native"
    tools/all_probes.sh "$seed" "$tmp/fast"
    exit
fi
if [ $short ]; then
    build fast "-O1 -march=native"
    while read -r args; do
        # shellcheck disable=SC2086
        case $args in *warm_shell*) b=;; *) b="--bin $tmp/fast";; esac
        MINIDB_BIN=$tmp/fast python3 tools/$args $b --seed "$seed" > "$tmp/out" 2>&1 || { python3 tools/sqlite_fused.py "${args%% *}" && continue; echo "few_rows: $args --seed $seed: $(grep -v ' 0 differ' "$tmp/out" | tail -n 5 | cut -c1-300)"; bad=1; }
    done << 'LIST'
around.py --each 1
around.py --tables --each 1 --bin tools/warm_shell.py
probe_mixed.py --rounds 8 --bin tools/warm_shell.py
probe_push.py --bin tools/warm_shell.py
probe_mixed.py --rounds 12
probe_own_index.py --rounds 12
probe_own_index.py --rounds 12 --rows 40
probe_collations.py --rounds 6
probe_search_filters.py --rounds 3
probe_nested.py --rounds 15
probe_union_all.py --rounds 15
probe_where_fix.py --rounds 10
probe_key_filter.py --rounds 12 --rows 300
probe_star_join.py --rounds 12 --rows 300
probe_join_bounds.py --rounds 20
probe_window_keys.py --rounds 25
probe_computed.py --rounds 4
probe_affinity_lookup.py --rounds 60
probe_errors.py --rounds 8 --rows 200
probe_vec_groups.py --rounds 5
probe_keyword_star.py --rounds 8 --rows 300
probe_cold_search.py --rounds 8 --rows 700
LIST
    [ $bad = 0 ] && echo "few_rows: ok"
    exit $bad
fi
build fast "-O2 -march=native"
build check "-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all"
python3 tests/run.py --bin "$tmp/fast" | tail -n 1 || bad=1
for b in fast check; do
    each=$([ $b = fast ] && echo 5 || echo 1)
    python3 tools/around.py --bin "$tmp/$b" --each "$each" --seed "$seed" | tail -n 4 | cut -c1-600 || bad=1
    python3 tools/around.py --bin "$tmp/$b" --tables --each "$each" --seed "$seed" | tail -n 4 | cut -c1-600 || bad=1
    python3 tools/around_changes.py --bin "$tmp/$b" --tables --seed "$seed" | tail -n 4 | cut -c1-600 || bad=1
    python3 tools/around_changes.py --bin "$tmp/$b" --seed "$seed" | tail -n 4 | cut -c1-600 || bad=1
done
sed "s#^\./minidb-check #$tmp/check #; s#^\./minidb #$tmp/fast #; s#/tmp/gate\.probe#$tmp/probe#g; s#\$(dirname \"\$0\")/\.\.#$PWD#" tools/gate_probes.sh > "$tmp/probes.sh"
bash "$tmp/probes.sh" "$seed" || bad=1
echo "few_rows: $([ $bad = 0 ] && echo ok || echo differences) (seed $seed)"
exit $bad
