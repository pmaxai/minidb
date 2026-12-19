#!/usr/bin/env python3
"""x [NOT] IN (SELECT …) probe against Python's sqlite3: the subquery
values go into a hash set (eval.c in_set_*) once tested twice, so the
comparison affinities (numeric / text / blob / none columns and
expressions), NULLs on either side, 1 = 1.0, and correlated subqueries
must give the same answers as the plain loop. Long constant lists too. Outputs compared in order.
Usage: tools/probe_in_set.py [SEED] [BIN]"""
import json
import random
import sqlite3
import subprocess
import sys

random.seed(int(sys.argv[1]) if len(sys.argv) > 1 else 1)
binary = sys.argv[2] if len(sys.argv) > 2 else "./minidb"


def val():
    k = random.randint(0, 7)
    if k == 0:
        return "NULL"
    if k == 1:
        return str(random.randint(-2, 12))
    if k == 2:
        return str(random.randint(-2, 12) / 2)
    if k == 3:
        return "'" + str(random.randint(-2, 12)) + "'"
    if k == 4:
        return "'" + str(random.randint(-2, 12) / 2) + "'"
    if k == 5:
        return "'" + random.choice(["a", "b", " 3", "3x", ""]) + "'"
    if k == 6:
        return "x'" + random.choice(["33", "61", "00"]) + "'"
    return str(random.randint(0, 12))


stmts = ["CREATE TABLE t (i INTEGER, r REAL, s TEXT, n NUMERIC, b BLOB, x);",
         "CREATE TABLE u (i INTEGER, r REAL, s TEXT, n NUMERIC, b BLOB, x);"]
for tab, cnt in (("t", 80), ("u", 40)):
    stmts.append(f"INSERT INTO {tab} VALUES " + ",".join(
        "(" + ", ".join(val() for _ in range(6)) + ")" for _ in range(cnt)) + ";")
COLS = ["i", "r", "s", "n", "b", "x"]
LEFT = COLS + ["i + 0", "s || ''", "CAST(x AS TEXT)", "CAST(s AS INTEGER)", "-r", "1", "'3'", "NULL"]
for _ in range(300):
    left = random.choice(LEFT)
    right = random.choice(COLS + ["i * 1", "s || ''", "CAST(r AS TEXT)", "NULL", "x + 0"])
    neg = random.choice(["", "NOT "])
    where = random.choice(["", " WHERE u.i > 3", " WHERE u.x IS NOT NULL", " WHERE u.s < 'b'"])
    if random.random() < 0.25:
        lst = ", ".join(random.choice([val(), "1 + 1", "'1' || '0'", "CAST(4 AS TEXT)"]) for _ in range(random.randint(8, 20)))
        q = random.choice([f"SELECT rowid, {left} {neg}IN ({lst}) FROM t;",
                           f"SELECT count(*) FROM t WHERE {left} {neg}IN ({lst});"])
    elif random.random() < 0.15:
        q = f"SELECT rowid, {left} {neg}IN (SELECT {right} FROM u WHERE u.i = t.i OR u.i > 8) FROM t;"
    else:
        q = random.choice([f"SELECT rowid, {left} {neg}IN (SELECT {right} FROM u{where}) FROM t;",
                           f"SELECT count(*) FROM t WHERE {left} {neg}IN (SELECT {right} FROM u{where});"])
    stmts.append(q)
out = subprocess.run([binary, "--json"], input="\n".join(stmts), capture_output=True, text=True).stdout.strip().split("\n")
db = sqlite3.connect(":memory:")
bad = 0
for st, line in zip(stmts, out):
    m = json.loads(line)
    try:
        got = [list(r) for r in db.execute(st).fetchall()]
        if st.startswith("SELECT") and (not m.get("ok") or m["rows"] != got):
            bad += 1
            if bad < 4:
                print("DIFF", st, got[:8], str(m)[:300])
    except sqlite3.Error as e:
        if m.get("ok"):
            bad += 1
            print("SQLITE ERR", st, e, m)
print("queries", len(stmts), "outputs", len(out), "bad", bad)
