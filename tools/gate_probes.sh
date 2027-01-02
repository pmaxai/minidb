#!/bin/bash
# Short runs of the probes that find what the tests do not: tables read in
# part from a file, a process per statement, indexes of all kinds, joins
# and subqueries per group. New random numbers every time.
#   tools/gate_probes.sh [SEED, default from the clock]
# Exits 1 if one differs; its output is in /tmp/gate.probe.N then. Where
# sqlite3 works out bm25() with fused multiply-adds (ARM64, as gcc compiles
# it there), its ranks differ in the last digit from those of x86-64, which
# minidb has everywhere: what the probes with ranks find is only noted then.
cd "$(dirname "$0")/.." || exit 1
seed=${1:-$(($(date +%s) % 1000000))}
n=0
bad=0
run() { # BIN PROBE ARGS…
    local out=/tmp/gate.probe.$1 bin=$2 probe=$3
    shift 3
    timeout 300 python3 "tools/$probe" --bin "$bin" --seed "$seed" "$@" > "$out" 2>&1
    tail -n 1 "$out" | grep -Eq '(^ok$|(^|[^0-9])0 (differ|problems|wrong))'
}
while read -r args; do
    n=$((n + 1))
    # shellcheck disable=SC2086
    run $n $args &
    pids[n]=$!
    what[n]=$args
    [ $((n % 2)) = 0 ] || continue
    for i in $((n - 1)) $n; do
        wait "${pids[i]}" && continue
        echo "gate: ${what[i]} --seed $seed: $(tail -n 1 "/tmp/gate.probe.$i" | cut -c1-200)"
        probe=${what[i]#* }
        python3 tools/sqlite_fused.py "${probe%% *}" && echo "gate: (only noted: sqlite3's ranks here)" || bad=1
    done
done << 'LIST'
./minidb probe_cold.py --rounds 12
./minidb probe_cold_write.py --rounds 12
./minidb-check probe_cold.py --rounds 2
./minidb-check probe_index_values.py --file --rounds 12
./minidb probe_index_pick.py --file --rounds 25
./minidb probe_index_values.py --file --rounds 25
./minidb probe_cold_ends.py --rounds 8
./minidb probe_cold_where.py --rounds 8
./minidb-check probe_cold_where.py --rounds 1 --queries 80
./minidb probe_index_alter.py --rounds 12
./minidb probe_join_groups.py --rounds 8
./minidb probe_parents.py --rounds 4
./minidb probe_end_rows.py --rounds 60
./minidb probe_window_steps.py --rounds 50
./minidb-check probe_window_steps.py --rounds 5 --seed 3
./minidb probe_fk_replace.py --rounds 60
./minidb-check probe_fk_replace.py --rounds 8 --seed 5
./minidb probe_end_rows.py --rounds 15 --big
./minidb probe_compound.py --ties --n 4000
./minidb probe_compound.py --coll --n 1500
./minidb probe_compound.py --n 1500
./minidb-check probe_compound.py --ties --n 400 --seed 7
./minidb probe_key_filter.py --rounds 5
./minidb probe_worker_wake.py --blocks 12
./minidb-check probe_worker_wake.py --blocks 4 --rows 6000
./minidb probe_star_join.py --rounds 5
./minidb probe_bulk_keys.py --rounds 60
./minidb-check probe_bulk_keys.py --rounds 12 --seed 50
./minidb probe_bulk_keys.py --file --rounds 15
./minidb probe_added_columns.py --rounds 12
./minidb-check probe_added_columns.py --rounds 3 --steps 30
./minidb probe_join_bounds.py --rounds 15
./minidb-check probe_join_bounds.py --rounds 4 --seed 50
./minidb probe_window_keys.py --rounds 40
./minidb-check probe_window_keys.py --rounds 12 --seed 50
./minidb probe_sub_groups.py --rounds 3 --rows 2000
./minidb probe_sub_ranges.py --rounds 8
./minidb-check probe_sub_ranges.py --rounds 2 --seed 50
./minidb probe_sub_joins.py --rounds 8
./minidb probe_or_order.py --rounds 80
./minidb-check probe_or_order.py --rounds 15
./minidb probe_join_or.py --rounds 60
./minidb-check probe_join_or.py --rounds 10
./minidb probe_window_lead.py --rounds 40
./minidb-check probe_window_lead.py --rounds 6
./minidb probe_vec_forms.py
./minidb probe_exists_in.py --rounds 4
./minidb probe_row_lists.py --rounds 3 --queries 40
./minidb probe_vec_ranges.py --rounds 20
./minidb probe_vec_values.py --rounds 8
./minidb probe_vec_groups.py --rounds 5
./minidb probe_errors.py --rounds 6
./minidb probe_keyword_star.py --rounds 5
./minidb probe_cold_search.py --rounds 4
./minidb probe_tie_rows.py --rounds 40
./minidb probe_vec_ranges.py --rounds 3 --rows 30000 --seed 700
./minidb probe_join_keys.py --rounds 60
./minidb probe_computed.py --rounds 12
./minidb probe_search_filters.py --rounds 5
./minidb probe_collations.py --rounds 10
./minidb probe_own_index.py --rounds 12
./minidb probe_nested.py --rounds 20
./minidb probe_nested.py --rounds 12 --rows 40
./minidb-check probe_nested.py --rounds 4 --rows 40
./minidb probe_where_fix.py --rounds 20
./minidb probe_where_fix.py --rounds 10 --order
./minidb-check probe_where_fix.py --rounds 3
./minidb probe_union_all.py --rounds 25
./minidb probe_stacked.py --rounds 25
./minidb probe_one_row.py --rounds 15
./minidb-check probe_one_row.py --rounds 2 --seed 50
./minidb-check probe_stacked.py --rounds 3 --seed 60
./minidb-check probe_union_all.py --rounds 3
./minidb probe_update_sub.py --statements 200
./minidb probe_memory.py
./minidb-check probe_own_index.py --rounds 2 --rows 1000
./minidb probe_affinity_lookup.py --rounds 80
./minidb-check probe_search_filters.py --rounds 1 --queries 40
./minidb-check probe_computed.py --rounds 2
./minidb-check probe_exists_in.py --rounds 1 --rows 4200
./minidb-check probe_row_lists.py --rounds 1 --queries 30 --seed 50
./minidb-check probe_vec_ranges.py --rounds 3 --seed 50
./minidb-check probe_vec_values.py --rounds 2 --seed 50
./minidb-check probe_vec_groups.py --rounds 2 --seed 60
./minidb-check probe_errors.py --rounds 3 --rows 300 --seed 60
./minidb-check probe_keyword_star.py --rounds 2 --queries 30 --seed 60
./minidb-check probe_tie_rows.py --rounds 6 --seed 50
./minidb-check probe_join_keys.py --rounds 25 --seed 5000
./minidb probe_fold_subs.py --rounds 40
./minidb-check probe_fold_subs.py --rounds 10
./minidb-check probe_sub_joins.py --rounds 2 --rows 4500 --seed 50
./minidb-check probe_index_pick.py --rounds 8
./minidb-check probe_procs.py --rounds 5
./minidb probe_changes.py --steps 300
./minidb probe_dates.py --n 20000
./minidb probe_exprs.py --n 20000 --depth 3
./minidb probe_json.py --n 10000
./minidb probe_mixed.py --rounds 12
./minidb-check probe_mixed.py --rounds 2 --n 300
./minidb probe_printf.py --n 10000
./minidb-check probe_exprs.py --n 5000
./minidb-check probe_json.py --n 3000
./minidb-check probe_changes.py --steps 80
./minidb probe_cold_cover.py --rounds 2
./minidb-check probe_cold_cover.py --rounds 1 --rows 5000
./minidb-check probe_vec_huge.py --rounds 4
./minidb probe_embed_queries.py --rounds 8
./minidb-check probe_embed_queries.py --rounds 2
./minidb probe_first_use.py --rounds 3
./minidb-check probe_first_use.py --rounds 1
./minidb index_numbers_same.py --rounds 3
./minidb-check index_numbers_same.py --file --rounds 1
./minidb-check fuzz_file.py --rounds 100
./minidb probe_cold_kept.py --rounds 2
./minidb-check probe_cold_kept.py --rounds 1
./minidb probe_cold_join.py --rounds 12
./minidb-check probe_cold_join.py --rounds 2
./minidb probe_fts_cold.py --rounds 3
./minidb-check probe_fts_cold.py --rounds 1
tools/cold_shell.py probe_sub_groups.py --rounds 2 --queries 30
tools/cold_shell.py probe_sub_ranges.py --rounds 1 --queries 40
tools/cold_shell.py probe_sub_joins.py --rounds 1 --queries 30
tools/cold_shell.py probe_vec_groups.py --rounds 6
tools/cold_shell.py probe_near_caps.py --rounds 2
./minidb probe_mix_scores.py --rounds 2 --rows 6000
./minidb probe_file_exact.py --rounds 5
./minidb-check probe_file_exact.py --rounds 2 --queries 12
tools/cold_shell.py probe_first_pages.py --rounds 6
./minidb probe_newest.py --rounds 4
./minidb probe_cold_subs.py --rounds 3 --queries 50
./minidb probe_cold_star.py --rounds 3 --queries 50
tools/cold_shell.py probe_search_joins.py --rounds 5
tools/cold_shell.py probe_vec_ranges.py --rounds 3 --queries 30
tools/cold_shell.py probe_one_row.py --rounds 5
tools/cold_shell.py probe_keyword_star.py --rounds 3
tools/cold_shell.py probe_fts_shapes.py --rounds 5
./minidb probe_first_pages.py --rounds 12
./minidb probe_search_mix.py --queries 1500
./minidb-check probe_search_mix.py --queries 150
./minidb-check probe_first_pages.py --rounds 2
./minidb-check probe_newest.py --rounds 1 --queries 40 --rows 5000
./minidb-check probe_cold_subs.py --rounds 1 --queries 30
./minidb-check probe_cold_star.py --rounds 1 --queries 30
./minidb-check probe_parents.py --rounds 1 --queries 40
./minidb probe_cold_counts.py --rounds 5
./minidb-check probe_cold_counts.py --rounds 1
tools/rowid_shell.py probe_exists_in.py --rounds 3
tools/warm_shell.py probe_mixed.py --rounds 12
tools/warm_shell.py probe_index_values.py --rounds 8
tools/rowid_shell.py probe_sub_joins.py --rounds 8
tools/no_id_shell.py probe_end_rows.py --rounds 12
tools/no_id_shell.py probe_parents.py --rounds 12 --queries 40
tools/procs_shell.py probe_alter.py --rounds 4
tools/procs_shell.py probe_txn.py --statements 300
tools/param_shell.py probe_index_pick.py --rounds 8
tools/serve_shell.py probe_index_values.py --rounds 8
tools/serve_shell.py probe_txn.py
tools/param_shell.py probe_upsert.py --rounds 8
tools/serve_shell.py probe_upsert.py --rounds 8
tools/twist_shell.py probe_index_pick.py --rounds 6
tools/twist_shell.py probe_changes.py --steps 200
./minidb probe_typos.py --rounds 1
./minidb-check probe_typos.py --rounds 1
./minidb probe_keywords.py
./minidb probe_jsonb.py --rounds 4000
./minidb-check probe_jsonb.py --rounds 800
./minidb probe_having.py --rounds 20
./minidb-check probe_having.py --rounds 5
./minidb realtext.py --n 4000
./minidb-check realtext.py --n 1000
./minidb probe_triggers.py --rounds 40
./minidb-check probe_triggers.py --rounds 12 --file
tools/serve_shell.py probe_triggers.py --rounds 8
tools/param_shell.py probe_triggers.py --rounds 8
./minidb-check probe_triggers.py --rounds 12 --temp --file
./minidb-check probe_temp.py
./minidb probe_fts_shapes.py --rounds 25
./minidb-check probe_fts_shapes.py --rounds 5 --file
tools/param_shell.py probe_fts_shapes.py --rounds 6
./minidb probe_json_skim.py --n 8000
./minidb probe_json_nest.py --rounds 10
./minidb-check probe_json_skim.py --n 3000
./minidb probe_filter_scan.py --sqlite --rows 2500
./minidb-check probe_filter_scan.py --sqlite --rows 2100 --queries 100
./minidb probe_vec_shapes.py --rounds 6
./minidb-check probe_vec_shapes.py --rounds 2 --file
./minidb probe_fts_topk.py --rows 400 --dml 0.05
./minidb probe_fkeys.py --rounds 60
./minidb-check probe_fkeys.py --rounds 15 --seed 500 --file
tools/serve_shell.py probe_fkeys.py --rounds 6 --plain
tools/param_shell.py probe_fkeys.py --rounds 6
./minidb probe_fkeys.py --rounds 8 --process
./minidb probe_norowid.py --rounds 150
./minidb probe_norowid.py --rounds 30 --rows 60
./minidb-check probe_norowid.py --rounds 30 --file
tools/serve_shell.py probe_norowid.py --rounds 8
tools/param_shell.py probe_norowid.py --rounds 8
./minidb probe_colexpr.py --rounds 6
./minidb-check probe_colexpr.py --rounds 3
./minidb probe_rerun.py --n 300 --rows 90
./minidb-check probe_rerun.py --n 200 --rows 50
./minidb probe_orders.py --rounds 200
./minidb-check probe_orders.py --rounds 40
./minidb probe_vec_topk.py --rows 17000 --rounds 12
./minidb-check probe_vec_topk.py --rows 1200 --rounds 20
./minidb-check probe_search_joins.py --rounds 8
./minidb probe_vec_cold.py --rounds 4
./minidb probe_schema.py --session --rounds 80
./minidb-check probe_schema.py --rounds 5
./minidb probe_distinct.py --rounds 3
./minidb probe_push.py --rounds 15
./minidb probe_using.py --rounds 25
./minidb probe_window_ties.py --rounds 12
./minidb probe_join_topk.py --rows 80 --rounds 15
./minidb-check probe_window_ties.py --rounds 2
./minidb-check probe_using.py --rounds 3
./minidb around.py --each 8
./minidb-check around.py --each 2
./minidb around.py --tables --seed 2
./minidb-check around.py --tables --seed 3 --each 1
./minidb around_changes.py --tables --seed 3
./minidb probe_union_types.py
./minidb probe_recursion.py --rounds 3
./minidb probe_with_again.py --rounds 6
./minidb-check probe_with_again.py --rounds 2
./minidb probe_cte_order.py --rounds 80
./minidb-check probe_cte_order.py --rounds 8
./minidb probe_right_order.py --rounds 80
./minidb-check probe_right_order.py --rounds 8
./minidb probe_item_order.py --rounds 120
./minidb-check probe_item_order.py --rounds 12
./minidb probe_join_items.py --rounds 120
./minidb-check probe_join_items.py --rounds 12
./minidb probe_update_order.py --rounds 300
./minidb-check probe_update_order.py --rounds 30
./minidb probe_update_moves.py --rounds 1000
./minidb-check probe_update_moves.py --rounds 60
./minidb probe_distinct_calls.py --rounds 200
./minidb-check probe_distinct_calls.py --rounds 20
./minidb probe_limit_subs.py --rounds 60
./minidb-check probe_limit_subs.py --rounds 8
./minidb probe_one_value.py --rounds 60
./minidb-check probe_one_value.py --rounds 6
./minidb probe_item_ends.py --rounds 60
./minidb-check probe_item_ends.py --rounds 8
tools/cold_shell.py probe_item_ends.py --rounds 12 --rows 9000 --writes
./minidb probe_lead_items.py --rounds 10 --rows 9000
./minidb-check probe_lead_items.py --rounds 2 --rows 5000
./minidb probe_top_groups.py --rounds 8
./minidb probe_col_topk.py --queries 500
./minidb-check probe_top_groups.py --seed 2 --rounds 1
./minidb-check probe_union_types.py --seed 2 --rounds 1
./minidb-check probe_recursion.py --seed 2 --rounds 1 --queries 400
./minidb around_changes.py --rounds 2 --seed 1
./minidb around_changes.py --file --seed 2
./minidb-check around_changes.py --stages 1,2,5,13 --often 0.4 --seed 1
./minidb around_vec.py --stages 3,7,8 --each 6 --seed 1
./minidb-check around_vec.py --stages 3,8 --each 2 --seed 1
./minidb probe_list_codes.py --rounds 4
./minidb-check probe_list_codes.py --rounds 2 --queries 20
LIST
[ $bad = 0 ] || exit 1
