#!/usr/bin/env python3
"""In-process timing of the bench's "other queries", split into parts and
alternated between binaries: each binary gets one ./minidb --json process
with the bench's big/cats/tags data (1M rows by default) and indexes;
then every round runs each part once per binary, and the medians are
printed. Results are checked against sqlite3 once per binary.

Parts: range_agg (count/sum over a val BETWEEN slice), range_limit
(val > x ORDER BY val, id LIMIT 10), group_by, pk_lookup, index_lookup,
join3.

usage: tools/sql_parts.py [--bin ./minidb[,/tmp/before/minidb]] [--rows 1000000]
                          [--rounds 5] [--parts range_agg,group_by]"""
import argparse
import os
import random
import sqlite3
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "tests"))
import bench as B  # noqa: E402


def make_parts(n, r):
    parts = {}
    parts["range_agg"] = []
    parts["range_limit"] = []
    for _ in range(500):
        a = r.uniform(0, 1400)
        parts["range_agg"].append(f"SELECT count(*), sum(grp) FROM big WHERE val BETWEEN {a:.3f} AND {a + 5:.3f};")
        a = r.uniform(0, 1400)
        parts["range_limit"].append(f"SELECT id, val FROM big WHERE val > {a:.3f} ORDER BY val, id LIMIT 10;")
    parts["group_by"] = [f"SELECT grp % {m}, count(*), sum(val), min(name) FROM big GROUP BY grp % {m};"
                         for m in [50, 7, 300, 2, 999]]
    parts["pk_lookup"] = [f"SELECT name FROM big WHERE id = {r.randint(1, n)};" for _ in range(5000)]
    parts["index_lookup"] = [f"SELECT id FROM big WHERE name = 'n{r.randint(0, 99990)}';" for _ in range(5000)]
    parts["join3"] = []
    for _ in range(100):
        a = r.randint(1, max(1, n - 2000))
        parts["join3"].append("SELECT cats.label, count(*), sum(tags.tag) FROM big JOIN cats ON big.grp = cats.id "
                              f"JOIN tags ON tags.big_id = big.id WHERE big.id BETWEEN {a} AND {a + 2000} "
                              "GROUP BY cats.label ORDER BY cats.label;")
    return parts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rows", type=int, default=1_000_000)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--parts", default="")
    args = ap.parse_args()
    bins = [os.path.abspath(b) for b in args.bin.split(",")]
    n = args.rows
    rows = [(i, i % 1000, (i * 7919 % 10007) / 7.0, f"n{i * 31 % 99991}") for i in range(1, n + 1)]
    cats = [(i, f"label{i % 37}") for i in range(1000)]
    tags = [(i, i % 13) for i in range(1, n + 1, 10)]
    setup = ["CREATE TABLE big (id INTEGER PRIMARY KEY, grp INTEGER, val REAL, name TEXT);",
             "CREATE TABLE cats (id INTEGER PRIMARY KEY, label TEXT);",
             "CREATE TABLE tags (big_id INTEGER, tag INTEGER);", "BEGIN;"]
    for s in range(0, n, 1000):
        setup.append("INSERT INTO big VALUES " + ", ".join(f"({a}, {b}, {c!r}, '{d}')" for a, b, c, d in rows[s:s + 1000]) + ";")
    setup.append("COMMIT;")
    setup.append("INSERT INTO cats VALUES " + ", ".join(f"({a}, '{b}')" for a, b in cats) + ";")
    for s in range(0, len(tags), 1000):
        setup.append("INSERT INTO tags VALUES " + ", ".join(f"({a}, {b})" for a, b in tags[s:s + 1000]) + ";")
    setup += ["CREATE INDEX big_name ON big (name);", "CREATE INDEX big_val ON big (val);",
              "CREATE INDEX tags_big ON tags (big_id);"]
    ref = sqlite3.connect(":memory:")
    for st in setup:
        if st not in ("BEGIN;", "COMMIT;"):
            ref.execute(st)
    parts = make_parts(n, random.Random(5))
    if args.parts:
        parts = {k: v for k, v in parts.items() if k in args.parts.split(",")}
    work = tempfile.mkdtemp(prefix="sql_parts_")
    engines = []
    for i, b in enumerate(bins):
        e = B.Engine(b, os.path.join(work, f"db{i}.db"), dict(os.environ), work)
        _, res = e.run(setup, 3000)
        B.check_ok(res, "setup")
        for name, stmts in parts.items():
            _, res = e.run(stmts, 600)
            B.check_ok(res, name)
            bad = 0
            for sql, got in zip(stmts, res):
                exp = [list(x) for x in ref.execute(sql.rstrip(";")).fetchall()]
                g = got.get("rows", [])
                ordered = "ORDER BY" in sql
                if not ordered:
                    exp, g = sorted(exp, key=repr), sorted(g, key=repr)
                if not B.rows_equal(exp, g):
                    bad += 1
            if bad:
                print(f"{b}: {name}: {bad} wrong")
        engines.append(e)
    times = {(i, k): [] for i in range(len(bins)) for k in parts}
    for _ in range(args.rounds):
        for name, stmts in parts.items():
            for i, e in enumerate(engines):
                secs, res = e.run(stmts, 600)
                times[(i, name)].append(secs)
    for name, stmts in parts.items():
        line = f"{name:13s} ({len(stmts):5d} queries)"
        for i, b in enumerate(bins):
            v = sorted(times[(i, name)])
            line += f"  [{i}] {v[len(v) // 2] * 1000:8.1f} ms"
        print(line)
    for e in engines:
        e.close()


if __name__ == "__main__":
    main()
