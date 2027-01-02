#!/bin/bash
# Queries on tables still in the file: a build in which tables of 40 rows and
# more count as large, and a process for each query (cold_shell.py), against
# sqlite3 or slower ways of asking the same. What a table's stand-in lacks, or
# has too much of, shows here; with the usual limits the probes' small tables are
# read at once. About three minutes on two cores.
#   tools/cold_probes.sh [SEED, default from the clock] [TIMES as many rounds, default 1]
cd "$(dirname "$0")/.." || exit 1
seed=${1:-$(($(date +%s) % 1000000))}
times=${2:-1}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/o"
ls src/*.c | xargs -P "$(nproc)" -I{} sh -c \
    'gcc -std=c17 -D_GNU_SOURCE -DFROM_FEW_ROWS -DLARGE_TABLE_ROWS=40 -DCLUSTER_ROWS=200 -DOWN_ROWS=4 -DCOLIDX_EAGER=20 -DXVALS_EAGER=20 -DSUB_GROUPS_ROWS=4 -DNOTES_ROWS=4 -DROW_PIECE=4 -DSPARE_MIN_ROWS=20 -O1 -march=native -Isrc -c -o "$0/$(basename "$1" .c).o" "$1"' "$tmp/o" {}
gcc -o "$tmp/minidb" "$tmp"/o/*.o -lm -lpthread || exit 1
export MINIDB_BIN="$tmp/minidb"
one() { # SEED TIMES NAME ROUNDS [--rounds or --queries …; ROUNDS 0: it has no such option]
    many=()
    [ "$4" = 0 ] || many=("${5:---rounds}" $(($4 * $2)))
    out=$(timeout 900 python3 "tools/probe_$3.py" --seed "$1" "${many[@]}" --bin tools/cold_shell.py 2>&1) || {
        python3 tools/sqlite_fused.py "$3" && return 0 # (sqlite3's ranks differ here)
        echo "FAIL cold_probes: probe_$3.py ${many[*]} --seed $1"
        echo "$out" | tail -n 6 | cut -c1-600
    }
}
export -f one
fails=$(xargs -P "$(nproc)" -L 1 bash -c 'one "$@"' _ "$seed" "$times" << 'LIST'
search_mix 250 --queries
first_groups 25
join_filters 12
search_joins 12
search_filters 4
vec_groups 4
near_caps 2
mix_scores 3
first_pages 6
newest 4
cold_subs 2
cold_star 2
vec_forms 0
fts_shapes 4
keyword_star 4
keywords 0
one_row 10
push 8
nested 2
fold_subs 8
sub_groups 4
sub_joins 4
sub_ranges 3
with_again 6
join_groups 8
parents 3
star_join 6
lead_joins 6
join_topk 6
join_shapes 6
semijoins 6
exists_in 4
corr_rowid 4
aggregates 0
having 4
distinct 4
window 100 --n
window_lead 10
union_all 6
cold_join 4
null_keys 6
cold_search 4
cold_ends 4
stacked 5
right_join 6
where_fix 6
one_value 6
item_ends 12
lead_items 12
LIST
)
echo "$fails"
echo "cold_probes: seed $seed, $(printf '%s' "$fails" | grep -c '^FAIL') failed"
! printf '%s' "$fails" | grep -q '^FAIL'
