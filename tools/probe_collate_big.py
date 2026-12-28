#!/usr/bin/env python3
"""Collations on a table past the fast-path sizes (9000 rows: column
copies, column indexes kept through writes, top-k, text GROUP BY and
min/max by prefix) against sqlite3 without indexes: NOCASE and RTRIM
columns, explicit COLLATE in comparisons, IN, BETWEEN, LIKE, GROUP BY,
DISTINCT, ORDER BY … LIMIT both ways, joins, and a random subset of
indexes (plain, NOCASE on a BINARY column, two columns), with single-row
INSERTs, DELETEs (one row, ranges) and UPDATEs between the queries.

  tools/probe_collate_big.py [--bin B] [--seed S]
"""
import sqlite3, subprocess, json, random, sys

from probe_options import options

OPT = options()
binp = OPT.bin; seed = OPT.seed
rng = random.Random(seed)
W = ["apple", "Apple", "APPLE", "apple ", "Apple  ", "b", "B", "B ", "", " ", "zeta", "Zeta", "äpfel", "ÄPFEL", "cherry", "Cherry ", "a", "A", "ab", "AB", "abc"]
def lit(): return "'" + rng.choice(W) + "'"
rows = ", ".join(f"({i}, {lit()}, {lit()}, {lit()}, {rng.randint(0, 9)})" for i in range(1, 9001))
setup = ["CREATE TABLE c (id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE, b TEXT COLLATE RTRIM, c TEXT, n INTEGER)", f"INSERT INTO c VALUES {rows}"]
idx = ["CREATE INDEX c_a ON c (a)", "CREATE INDEX c_b ON c (b)", "CREATE INDEX c_c ON c (c)", "CREATE INDEX c_cn ON c (c COLLATE NOCASE)", "CREATE INDEX c_an ON c (a, n)"]
setup += rng.sample(idx, rng.randint(0, len(idx)))
qs = []
for _ in range(150):
    col = rng.choice(["a", "b", "c"]); ex = rng.choice(["", "", " COLLATE NOCASE", " COLLATE BINARY", " COLLATE RTRIM"])
    op = rng.choice(["=", "<", ">", "<=", ">=", "!=", "IS"])
    k = rng.randint(0, 11)
    q = [f"SELECT count(*), sum(id) FROM c WHERE {col}{ex} {op} {lit()}",
         f"SELECT id FROM c WHERE {col}{ex} = {lit()} ORDER BY id LIMIT 7",
         f"SELECT count(*) FROM c WHERE {col}{ex} IN ({lit()}, {lit()}, {lit()})",
         f"SELECT count(*) FROM c WHERE {col}{ex} BETWEEN {lit()} AND {lit()}",
         f"SELECT {col}{ex} AS v, count(*) FROM c GROUP BY v ORDER BY v{ex}, 2",
         f"SELECT min({col}{ex}), max({col}{ex}), count(DISTINCT {col}{ex}) FROM c",
         f"SELECT id, {col} FROM c ORDER BY {col}{ex}, id LIMIT 6",
         f"SELECT id, {col} FROM c ORDER BY {col}{ex} DESC, id DESC LIMIT 6",
         f"SELECT count(*) FROM (SELECT DISTINCT {col}{ex} FROM c)",
         f"SELECT {col}, n, count(*) FROM c WHERE n < 3 GROUP BY {col}{ex}, n ORDER BY 1{ex}, 2 LIMIT 20",
         f"SELECT count(*) FROM c x JOIN c y ON x.{col} = y.{rng.choice(['a','b','c'])}{ex} WHERE x.id < 40 AND y.id < 400",
         f"SELECT count(*) FROM c WHERE {col}{ex} LIKE {lit()[:-1]}%'"][k]
    qs.append(q)
    w = rng.random()
    if w < 0.25:
        qs.append(f"INSERT INTO c (a, b, c, n) VALUES ({lit()}, {lit()}, {lit()}, {rng.randint(0, 9)})")
    elif w < 0.35:
        qs.append(f"DELETE FROM c WHERE id = {rng.randint(1, 9000)}")
    elif w < 0.40:
        qs.append(f"DELETE FROM c WHERE id BETWEEN {(lo := rng.randint(1, 9000))} AND {lo + rng.randint(0, 40)}")
    elif w < 0.45:
        qs.append(f"UPDATE c SET {rng.choice(['a', 'b', 'c', 'n'])} = {lit() if rng.random() < 0.8 else rng.randint(0, 9)} WHERE id = {rng.randint(1, 9000)}")
out = subprocess.run([binp, '--json'], input=";\n".join(setup + qs) + ";\n", capture_output=True, text=True).stdout.strip().split("\n")
db = sqlite3.connect(':memory:')
for s in setup[:2]: db.execute(s)   # (reference without indexes)
qs_all = qs
bad = 0
for q, o in zip(qs, out[len(setup):]):
    ref = [list(r) for r in db.execute(q).fetchall()]
    if not q.startswith('SELECT'): continue
    got = json.loads(o).get('rows')
    if got != ref:
        bad += 1
        if bad < 4: print('BAD', q, str(got)[:150], str(ref)[:150])
print(seed, setup[2:], len(qs), 'queries', bad, 'bad')
sys.exit(1 if bad else 0)
