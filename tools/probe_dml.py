#!/usr/bin/env python3
"""Randomized UPDATE/DELETE/INSERT OR REPLACE probe against Python's sqlite3
(SPEC hard rule 2): a 300-row table with indexes, 150 random statements whose
WHERE terms use the rowid, indexed columns and ranges (the access paths of
match_rows), then the whole table. Prints differences and a summary line.
Usage: tools/probe_dml.py [--bin B] [--seed S]
Known difference: UPDATE ... SET id = id + 1000 WHERE <index range> can hit
a UNIQUE error midway in SQLite (it updates in index order); minidb succeeds.
"""
import random, sqlite3, subprocess, json, sys

from probe_options import options

OPT = options()
random.seed(OPT.seed)
stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c REAL);",
         "CREATE INDEX t_a ON t(a);", "CREATE INDEX t_bc ON t(b, c);"]
vals = []
for i in range(1, 301):
    vals.append(f"({i}, {random.randint(0, 30)}, '{random.choice('xyz')}{random.randint(0, 5)}', {random.randint(0, 50) / 2})")
stmts.append("INSERT INTO t VALUES " + ",".join(vals) + ";")
def cond():
    k = random.randint(0, 7)
    if k == 0: return f"id = {random.randint(-5, 320)}"
    if k == 1: return f"a = {random.randint(0, 31)}"
    if k == 2: return f"id BETWEEN {random.randint(0, 300)} AND {random.randint(0, 300)}"
    if k == 3: return f"a > {random.randint(0, 30)} AND a <= {random.randint(0, 30)}"
    if k == 4: return f"b = '{random.choice('xyz')}{random.randint(0, 5)}'"
    if k == 5: return f"b = '{random.choice('xyz')}{random.randint(0, 5)}' AND c < {random.randint(0, 25)}"
    if k == 6: return f"a = '{random.randint(0, 30)}'"
    return f"id < {random.randint(0, 300)} AND a = {random.randint(0, 30)}"
for _ in range(150):
    k = random.random()
    if k < 0.4: stmts.append(f"UPDATE t SET a = a + {random.randint(-3, 3)}, c = c * 2 WHERE {cond()};")
    elif k < 0.55: stmts.append(f"DELETE FROM t WHERE {cond()};")
    elif k < 0.7: stmts.append(f"INSERT OR REPLACE INTO t VALUES ({random.randint(1, 330)}, {random.randint(0, 30)}, 'x{random.randint(0, 5)}', 1.5);")
    elif k < 0.8: stmts.append(f"UPDATE t SET id = id + 1000 WHERE {cond()};")
    else: stmts.append(f"SELECT count(*), sum(a), group_concat(id) FROM (SELECT id, a FROM t WHERE {cond()} ORDER BY id);")
stmts.append("SELECT * FROM t ORDER BY id;")
out = subprocess.run([OPT.bin, "--json"], input="\n".join(stmts), capture_output=True, text=True).stdout.strip().split("\n")
db = sqlite3.connect(":memory:")
bad = 0
for st, line in zip(stmts, out):
    m = json.loads(line)
    try:
        cur = db.execute(st)
        rows = [list(r) for r in cur.fetchall()]
        if st.startswith("SELECT") and (not m.get("ok") or m["rows"] != rows):
            bad += 1
            if bad < 3: print("DIFF", st, rows[:5], m)
        elif not m.get("ok"): bad += 1; print("ERR", st, m)
    except sqlite3.Error as e:
        if m.get("ok"): bad += 1; print("SQLITE ERR", st, e, m)
print("statements", len(stmts), "outputs", len(out), "bad", bad)
sys.exit(1 if bad else 0)
