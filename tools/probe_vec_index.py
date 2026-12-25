#!/usr/bin/env python3
"""Vector index (or vector scan) methods must give the reference method's
answers: the same random script (clustered and uniform vectors, cosine and
l2 indexes, filters, LIMIT/OFFSET, DESC, INSERT/UPDATE/DELETE between
queries, NULL and zero vectors, rollback) runs once with the reference
(all exact: MINIDB_VECTOR_RECALL=1; MINIDB_VECTOR_INDEX=flat, or MINIDB_VECTOR_SCAN=f32 for --area
vector_scan) and once with the method under test; every output line must
be equal (exit 1 if not). For vector_scan, tables get 20000 rows by
default (scans use the int8 copy from 16384 rows) and only some get a
vector index.
Usage: tools/probe_vec_index.py [--area vector_index|vector_scan]
       [--method ivf|clusters|sq8] [--bin ./minidb] [--seed S] [--rows N] [--rounds R]
       [--dims D …] (sizes to pick from; default 8 16 33)"""
import argparse
import math
import os
import random
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument("--area", default="vector_index", choices=["vector_index", "vector_scan"])
ap.add_argument("--method", default=None)
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--rows", type=int, default=None)
ap.add_argument("--rounds", type=int, default=3)
ap.add_argument("--dims", type=int, nargs="+", default=[8, 16, 33], help="vector sizes to pick from")
args = ap.parse_args()
SCAN = args.area == "vector_scan"
ENV, BASE = ("MINIDB_VECTOR_SCAN", "f32") if SCAN else ("MINIDB_VECTOR_INDEX", "flat")
args.method = args.method or ("clusters" if SCAN else "ivf")
args.rows = args.rows or (20000 if SCAN else 3000)
rng = random.Random(args.seed)


def vec(d, centres):
    if centres and rng.random() < 0.9:
        c = rng.choice(centres)
        v = [x + rng.gauss(0, 0.3) for x in c]
    else:
        v = [rng.gauss(0, 1) for _ in range(d)]
    return v


def lit(v):
    return "'[" + ",".join(f"{x:.5g}" for x in v) + "]'"


stmts = []
for r in range(args.rounds):
    d = rng.choice(args.dims)
    metric = rng.choice(["cosine", "l2"])
    dist = "vec_distance_cosine" if metric == "cosine" else "vec_distance_l2"
    centres = [[rng.gauss(0, 2) for _ in range(d)] for _ in range(rng.choice([0, 5, 40]))]
    t = f"t{r}"
    stmts.append(f"CREATE TABLE {t} (id INTEGER PRIMARY KEY, cat INTEGER, e VECTOR({d}));")
    rows = []
    for i in range(args.rows):
        rows.append(f"({i + 1}, {rng.randint(0, 9)}, {lit(vec(d, centres))})")
        if len(rows) == 500:
            stmts.append(f"INSERT INTO {t} VALUES " + ",".join(rows) + ";")
            rows = []
    if rows:
        stmts.append(f"INSERT INTO {t} VALUES " + ",".join(rows) + ";")
    if not SCAN or rng.random() < 0.3:
        stmts.append(f"CREATE VECTOR INDEX {t}_e ON {t} (e) METRIC {metric};")
    for _ in range(40):
        k = rng.choice([1, 5, 10, 50])
        where = rng.choice(["", "", " WHERE cat < 5", " WHERE cat = 3", " WHERE cat <> 2", " WHERE id % 3 = 0"])
        desc = rng.choice(["", "", "", " DESC"])
        off = rng.choice(["", "", " OFFSET 3"])
        q = lit([0] * d if rng.random() < 0.05 else vec(d, centres) if rng.random() < 0.8 else [rng.gauss(0, 5) for _ in range(d)])
        stmts.append(f"SELECT id, {dist}(e, {q}) AS dd FROM {t}{where} ORDER BY dd{desc}, id LIMIT {k}{off};")
        stmts.append(f"SELECT id FROM {t}{where} ORDER BY {dist}(e, {q}){desc} LIMIT {k}{off};")
        x = rng.random()
        if x < 0.15:
            nid = rng.randint(args.rows + 1, args.rows * 3)
            stmts.append(f"INSERT OR REPLACE INTO {t} VALUES ({nid}, {rng.randint(0, 9)}, {lit(vec(d, centres))});")
        elif x < 0.25:
            stmts.append(f"UPDATE {t} SET e = {lit(vec(d, centres))} WHERE id = {rng.randint(1, args.rows)};")
        elif x < 0.32:
            stmts.append(f"DELETE FROM {t} WHERE id % {rng.randint(20, 60)} = 0;")
        elif x < 0.36:
            stmts += ["BEGIN;", f"DELETE FROM {t} WHERE cat = {rng.randint(0, 9)};",
                      f"SELECT id FROM {t} ORDER BY {dist}(e, {q}) LIMIT 5;", "ROLLBACK;"]
        elif x < 0.38:
            stmts.append(f"UPDATE {t} SET e = NULL WHERE id = {rng.randint(1, args.rows)};")
            stmts.append(f"SELECT id FROM {t} ORDER BY {dist}(e, {q}) LIMIT 3;")
            stmts.append(f"DELETE FROM {t} WHERE e IS NULL;")
        elif x < 0.40 and metric == "cosine":
            stmts.append(f"UPDATE {t} SET e = '[{','.join(['0'] * d)}]' WHERE id = {rng.randint(1, args.rows)};")
            stmts.append(f"SELECT id FROM {t} ORDER BY {dist}(e, {q}) LIMIT 3;")
            stmts.append(f"DELETE FROM {t} WHERE {dist}(e, e) IS NULL;")
sql = "\n".join(stmts) + "\n"


def run(method):
    env = dict(os.environ, MINIDB_VECTOR_RECALL="1", **{ENV: method})
    return subprocess.run([args.bin, "--json"], input=sql, capture_output=True, text=True, env=env).stdout.split("\n")


flat, other = run(BASE), run(args.method)
# how many queries the method answered (EXPLAIN of every query)
plan_sql = "\n".join(("EXPLAIN QUERY PLAN " + s) if s.startswith("SELECT") else s for s in stmts) + "\n"
env = dict(os.environ, MINIDB_VECTOR_RECALL="1", **{ENV: args.method})
plans = subprocess.run([args.bin, "--json"], input=plan_sql, capture_output=True, text=True, env=env).stdout
used = plans.count("int8 bounds") + plans.count("in clusters") if SCAN else plans.count("USING VECTOR INDEX")
bad = sum(1 for a, b in zip(flat, other) if a != b) + abs(len(flat) - len(other))
for i, (a, b) in enumerate(zip(flat, other)):
    if a != b:
        print("DIFF", stmts[i][:150] if i < len(stmts) else "?", "\n " + BASE + ":", a[:200], "\n", args.method + ":", b[:200])
        break
print(f"{len(stmts)} statements, {sum(1 for s in stmts if s.startswith('SELECT'))} queries "
      f"({used} through the {'copies' if SCAN else 'index'}), {bad} differ")
sys.exit(1 if bad else 0)
