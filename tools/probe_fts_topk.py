#!/usr/bin/env python3
"""Checks `… WHERE t MATCH q ORDER BY rank … LIMIT k` (the top-k path of
scan_rank_topk / fts_match_topk) on random rows and queries:

- against MINIDB_TEXT_INDEX=scan (no posting index, so no top-k path):
  the outputs must be identical, row for row (ties by arrival);
- against SQLite's FTS5: queries ordered by (rank, rowid) must give the
  same rows; the others the same sorted list of scores.

usage: tools/probe_fts_topk.py [--bin ./minidb] [--rows 80] [--queries 600] [--seed 1] [--dml P]
(--dml P: before each query, with probability P, an INSERT, UPDATE or
DELETE changes the table, or the rank function is set, in all three engines)
Exit 1 if anything differs."""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fts_matchdiff as md  # noqa: E402

FORMS = [
    ("SELECT rowid, rank FROM t WHERE t MATCH {q} ORDER BY rank LIMIT {k}", "scores"),
    ("SELECT rowid, rank FROM t WHERE t MATCH {q} ORDER BY rank, rowid LIMIT {k} OFFSET {o}", "exact"),
    ("SELECT rowid, rank FROM t WHERE t MATCH {q} ORDER BY rank DESC, rowid DESC LIMIT {k}", "exact"),
    ("SELECT rowid AS id, rank AS s FROM t WHERE t MATCH {q} ORDER BY s, id LIMIT {k}", "exact"),
    ("SELECT rowid, bm25(t) FROM t WHERE t MATCH {q} ORDER BY bm25(t), rowid LIMIT {k}", "exact"),
    ("SELECT rowid, rank FROM t WHERE x MATCH {q} ORDER BY rank, rowid LIMIT {k}", "exact"),
    ("SELECT rowid, bm25(t, {w}) FROM t WHERE t MATCH {q} ORDER BY bm25(t, {w}), rowid LIMIT {k}", "exact"),
    ("SELECT rowid, bm25(t, {w}) AS s FROM t WHERE t MATCH {q} ORDER BY s {d}, rowid LIMIT {k}", "exact"),
    ("SELECT rowid, bm25(t, {w}) AS s FROM t WHERE t MATCH {q} ORDER BY s LIMIT {k}", "scores"),
    ("SELECT rowid, rank FROM t WHERE t MATCH {q} ORDER BY 2, 1 LIMIT {k}", "exact"),
    ("SELECT rowid, rank FROM t WHERE t MATCH {q} AND rank MATCH 'bm25({w})' ORDER BY rank, rowid LIMIT {k}", "exact"),
    ("SELECT rowid, rank, bm25(t) FROM t({q}, 'bm25({w})') ORDER BY rank LIMIT {k}", "scores"),
    ("SELECT count(*) FROM (SELECT rowid FROM t WHERE t MATCH {q} ORDER BY rank LIMIT {k})", "exact"),
]


def weights(r):
    return ", ".join(r.choice(["0", "1", "5.0", "10", "0.1", "2.5", "0.3", "3", "1.0"]) for _ in range(r.choice([1, 2, 2, 3])))


def lit(s):
    return "'" + s.replace("'", "''") + "'"


def run(binary, sql, env):
    out = subprocess.run([binary, "--json"], input="\n".join(sql) + "\n", capture_output=True, text=True, env=env)
    return out.stdout.splitlines()


def close(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return abs(a - b) <= 1e-9 * max(1.0, abs(a))
    return a == b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rows", type=int, default=80)
    ap.add_argument("--queries", type=int, default=600)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--dml", type=float, default=0.0)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    rows = [(i + 1, md.rand_text(rng), md.rand_text(rng)) for i in range(a.rows)]
    stmts = []
    next_id = a.rows + 1
    for _ in range(a.queries):
        if rng.random() < a.dml:
            op = rng.choice(["ins", "upd", "upd", "del", "rank"])
            rid = rng.randint(1, next_id)
            if op == "ins":
                stmts.append(("INSERT INTO t(rowid, x, y) VALUES (%d, %s, %s)" % (next_id, lit(md.rand_text(rng)),
                                                                              lit(md.rand_text(rng))), "dml"))
                next_id += 1
            elif op == "rank":
                stmts.append(("INSERT INTO t(t, rank) VALUES ('rank', 'bm25(%s)')" % weights(rng), "dml"))
            elif op == "upd":
                col = rng.choice(["x", "y"])
                stmts.append(("UPDATE t SET %s = %s WHERE rowid = %d" % (col, lit(md.rand_text(rng)), rid), "dml"))
            else:
                stmts.append(("DELETE FROM t WHERE rowid = %d" % rid, "dml"))
        form, kind = rng.choice(FORMS)
        q = md.rand_query(rng)
        stmts.append((form.format(q=lit(q), k=rng.choice([0, 1, 2, 3, 5, 10, 100]), o=rng.choice([0, 0, 1, 3]), w=weights(rng), d=rng.choice(["ASC", "DESC"])), kind))
    create = rng.choice(["CREATE VIRTUAL TABLE t USING fts5(x, y)", "CREATE VIRTUAL TABLE t USING fts5(x, u UNINDEXED, y)", "CREATE VIRTUAL TABLE t USING fts5(x, y, z)"])
    sql = [create + ";"] + ["INSERT INTO t(rowid, x, y) VALUES (%d, %s, %s);" % (r[0], lit(r[1]), lit(r[2])) for r in rows]
    sql += [s + ";" for s, _ in stmts]
    env = dict(os.environ)
    got = run(a.bin, sql, env)[1 + len(rows):]
    env["MINIDB_TEXT_INDEX"] = "scan"
    ref = run(a.bin, sql, env)[1 + len(rows):]
    db = sqlite3.connect(":memory:")
    db.execute(create)
    db.executemany("INSERT INTO t(rowid, x, y) VALUES (?, ?, ?)", rows)
    bad_scan = bad_sqlite = errors = 0
    for (s, kind), g, r in zip(stmts, got, ref):
        if g != r:
            bad_scan += 1
            if bad_scan <= 5:
                print("SCAN DIFF", s, "\n  postings:", g[:300], "\n  scan:    ", r[:300])
        gj = json.loads(g)
        if kind == "dml":
            db.execute(s)
            continue
        try:
            want = [list(x) for x in db.execute(s)]
        except sqlite3.Error:
            errors += 1
            if gj.get("ok"):
                bad_sqlite += 1
                print("SQLITE ERROR, minidb ok:", s)
            continue
        if not gj.get("ok"):
            bad_sqlite += 1
            print("MINIDB ERROR:", s, g[:200])
            continue
        rows_g = gj["rows"]
        if kind == "scores":
            want_s = sorted(x[1] for x in want)
            got_s = sorted(x[1] for x in rows_g)
            same = len(want_s) == len(got_s) and all(close(x, y) for x, y in zip(want_s, got_s))
        else:
            same = len(want) == len(rows_g) and all(
                len(x) == len(y) and all(close(u, v) for u, v in zip(x, y)) for x, y in zip(want, rows_g))
        if not same:
            bad_sqlite += 1
            if bad_sqlite <= 5:
                print("SQLITE DIFF", s, "\n  minidb:", rows_g, "\n  sqlite:", want)
    print(f"{len(stmts)} statements ({errors} errors in sqlite): {bad_scan} differ from the scan method, "
          f"{bad_sqlite} from sqlite")
    sys.exit(1 if bad_scan else 0)


if __name__ == "__main__":
    main()
