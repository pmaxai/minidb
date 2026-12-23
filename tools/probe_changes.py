#!/usr/bin/env python3
"""What is made from a table's rows and kept (copies of columns and
vectors, clusters, vector and keyword indexes) follows its changes by
notes of the rows changed lately (rownotes.h): random single and bulk
changes, transactions, savepoints and rollbacks between filters, vector
searches with and without an index and a filter, and MATCH, on tables of
several thousand rows; compared with sqlite3 (distances by a function
here). Run it with the checking build, too: that one compares what the
notes say with the rows.
Usage: tools/probe_changes.py [--bin ./minidb] [--seed S] [--steps N] [--rows N]"""
import argparse
import json
import math
import random
import sqlite3
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=random.randrange(1 << 30))
ap.add_argument("--steps", type=int, default=400)
ap.add_argument("--rows", type=int, default=9000)
args = ap.parse_args()
rnd = random.Random(args.seed)
D = 8
CENTERS = [[rnd.gauss(0, 1) for _ in range(D)] for _ in range(20)]


def vec():
    if rnd.random() < 0.01:
        return "NULL"
    c = rnd.choice(CENTERS)
    return "'[" + ",".join("%.4f" % (x + rnd.gauss(0, 0.3)) for x in c) + "]'"


def cosine(a, b):
    if a is None or b is None:
        return None
    x, y = json.loads(a), json.loads(b)
    p, q = math.sqrt(sum(v * v for v in x)), math.sqrt(sum(v * v for v in y))
    return 1 - sum(u * v for u, v in zip(x, y)) / (p * q) if p and q else None


p = subprocess.Popen([args.bin, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
db = sqlite3.connect(":memory:", isolation_level=None)
db.create_function("vec_distance_cosine", 2, cosine, deterministic=True)
log, checked = [], 0


def both(sql, near=False):
    global checked
    log.append(sql)
    p.stdin.write(sql + ";\n")
    p.stdin.flush()
    line = p.stdout.readline()
    try:
        mine = json.loads(line)
    except ValueError:
        sys.exit(f"seed {args.seed}: minidb ended after {len(log)} statements: {sql[:200]}")
    try:
        want = [list(r) for r in db.execute(sql).fetchall()]
    except sqlite3.Error as e:
        want = e
    if isinstance(want, sqlite3.Error) != (not mine["ok"]):
        fail(sql, mine, want)
    if "rows" in mine and not isinstance(want, sqlite3.Error):
        checked += 1
        got = mine["rows"]
        same = len(got) == len(want) and all(
            len(a) == len(b) and all(x == y or (isinstance(x, float) or isinstance(y, float)) and abs(x - y) < 2e-6 for x, y in zip(a, b))
            for a, b in zip(got, want))
        if near and not same:  # (float32 against double: rows about as near may change places)
            same = len(got) == len(want) and all(abs((a[1] or 0) - (b[1] or 0)) < 2e-6 for a, b in zip(got, want))
        if not same:
            fail(sql, got, want)


def fail(sql, got, want):
    name = f"/tmp/probe_changes_{args.seed}.sql"
    open(name, "w").write(";\n".join(log) + ";\n")
    sys.exit(f"seed {args.seed}, statement {len(log)} (all in {name}): {sql[:300]}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")


def num():
    return rnd.choice(["NULL", str(rnd.randint(-5, 90)), str(rnd.randint(-5, 90)), str(rnd.randint(-5, 90)), "3.5", str(rnd.randint(-40000, 90000))])


n = args.rows
both("CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT, s TEXT, emb VECTOR(%d))" % D)
both("CREATE VIRTUAL TABLE f USING fts5(x)")
step = 500
for lo in range(1, n + 1, step):
    both("INSERT INTO t VALUES " + ", ".join(
        f"({i * 2}, {i % 90}, {i % 7 if i % 50 else 'NULL'}, 'w{i % 40}', {vec()})" for i in range(lo, min(lo + step, n + 1))))
both(f"WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 3000) INSERT INTO f SELECT 'w' || v % 40 || ' x' || v % 7 FROM g")
both("CREATE INDEX t_a ON t(a)")
index = rnd.random() < 0.6
if index:
    p.stdin.write("CREATE VECTOR INDEX t_emb ON t(emb) METRIC cosine;\nPRAGMA vector_recall = 1;\n")
    p.stdin.flush()
    p.stdout.readline(), p.stdout.readline()
top = 2 * n
depth = 0


def some_id():
    return rnd.choice([rnd.randint(1, top + 3), rnd.randint(1, top + 3), rnd.randint(1, 30), rnd.randint(max(1, top - 30), top + 3)])


def change():
    global top
    i, k = some_id(), rnd.random()
    if k < 0.18:
        both(f"UPDATE t SET {rnd.choice(['a', 'b'])} = {num()} WHERE id = {i}")
    elif k < 0.26:
        both(f"UPDATE t SET emb = {vec()} WHERE id = {i}")
    elif k < 0.50:
        both(f"DELETE FROM t WHERE id = {i}")
    elif k < 0.55:
        both(f"DELETE FROM t WHERE id BETWEEN {i} AND {i + rnd.randint(1, 60)}")
    elif k < 0.58:
        both(f"DELETE FROM t WHERE a = {rnd.randint(0, 89)} AND b = {rnd.randint(0, 6)}")
    elif k < 0.72:
        both(f"INSERT INTO t(a, b, s, emb) VALUES ({num()}, {num()}, 'w1', {vec()})")
        top += 1
    elif k < 0.76:
        both(f"INSERT OR IGNORE INTO t VALUES ({i}, {num()}, {num()}, 'w2', {vec()})")
    elif k < 0.82:
        both(f"INSERT OR REPLACE INTO t VALUES ({i}, {num()}, {num()}, 'w3', {vec()}), ({some_id()}, {num()}, 1, 'w3', {vec()})")
    elif k < 0.87:
        both(f"INSERT INTO t VALUES ({i}, {num()}, 2, 'w4', {vec()}) ON CONFLICT (id) DO UPDATE SET a = excluded.a, emb = excluded.emb")
    elif k < 0.89:
        both(f"UPDATE t SET b = coalesce(b, 0) + 1 WHERE id % {rnd.choice([7, 97, 977])} = {rnd.randint(0, 6)}")
    elif k < 0.90:
        both(f"UPDATE OR IGNORE t SET id = id + {rnd.randint(-3, 3)} WHERE id = {i}")
    elif k < 0.95:
        both(rnd.choice([f"DELETE FROM f WHERE rowid = {rnd.randint(1, 3000)}", f"UPDATE f SET x = 'w{rnd.randint(0, 39)} y' WHERE rowid = {rnd.randint(1, 3000)}",
                         f"INSERT INTO f VALUES ('w{rnd.randint(0, 39)} z')"]))
    else:
        both(f"DELETE FROM t WHERE id = (SELECT max(id) FROM t)")


def transaction():
    global depth
    k = rnd.random()
    if depth == 0:
        both("BEGIN")
        depth = 1
    elif k < 0.3:
        both(f"SAVEPOINT s{depth}")
        depth += 1
    elif k < 0.5 and depth > 1:
        both(f"ROLLBACK TO s{depth - 1}")
    elif k < 0.7 and depth > 1:
        depth -= 1
        both(f"RELEASE s{depth}")
    else:
        both(rnd.choice(["COMMIT", "ROLLBACK"]))
        depth = 0


def query():
    k = rnd.random()
    if k < 0.35:
        both(f"SELECT count(*), sum(b), min(id), max(id) FROM t WHERE a {rnd.choice(['<', '>=', '=', '<>'])} {rnd.randint(-3, 88)}"
             + rnd.choice(["", " AND b = 3", " AND b > 2", " AND s = 'w3'"]))
    elif k < 0.42:
        both("SELECT count(*), count(a), sum(a), min(b), max(b) FROM t")
    elif k < 0.50:
        both(f"SELECT b, count(*), sum(a) FROM t GROUP BY b ORDER BY b LIMIT 9")
    elif k < 0.58:
        w = rnd.randint(0, 39)
        both(f"SELECT count(*), sum(rowid) FROM f WHERE f MATCH 'w{w}'")
    else:
        q = "'[" + ",".join("%.4f" % (x + rnd.gauss(0, rnd.choice([0.1, 3]))) for x in rnd.choice(CENTERS)) + "]'"
        where = rnd.choice(["", "", " AND a = 7", " AND a < 40", " AND b = 3 AND a >= 10", " AND s = 'w3'"])
        both(f"SELECT id, vec_distance_cosine(emb, {q}) d FROM t WHERE emb IS NOT NULL{where} ORDER BY d, id LIMIT {rnd.choice([1, 5, 10])}", near=True)


for _ in range(args.steps):
    for _ in range(rnd.choice([1, 1, 1, 2, 5])):
        change()
    if rnd.random() < 0.15:
        transaction()
    for _ in range(rnd.choice([1, 1, 2])):
        query()
p.stdin.close()
p.wait()
print(f"seed {args.seed}: {len(log)} statements, {checked} answers compared, {'with' if index else 'without'} a vector index, 0 differ")
