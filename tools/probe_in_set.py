#!/usr/bin/env python3
"""x [NOT] IN (SELECT …) probe against Python's sqlite3: the subquery
values go into a hash set (eval.c in_set_*) once tested twice, so the
comparison affinities (numeric / text / blob / none columns and
expressions), collations (NOCASE and RTRIM columns, COLLATE on either
side), NULLs on either side, 1 = 1.0, and correlated subqueries
must give the same answers as the plain loop. Long constant lists too. Outputs compared in order.
With --index, t has an index on every column, so `col IN (SELECT …)` and
`rowid IN (SELECT …)` are answered by lookups (narrow.c in_list: not for
correlated subqueries, nor when the comparison would convert the column).
Usage: tools/probe_in_set.py [SEED] [BIN] [--index]"""
import json
import random
import sqlite3
import subprocess
import sys

INDEXED = "--index" in sys.argv
argv = [a for a in sys.argv if a != "--index"]
random.seed(int(argv[1]) if len(argv) > 1 else 1)
binary = argv[2] if len(argv) > 2 else "./minidb"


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
        return "'" + random.choice(["a", "b", " 3", "3x", "", "A", "B", "a ", "A  "]) + "'"
    if k == 6:
        return "x'" + random.choice(["33", "61", "00"]) + "'"
    return str(random.randint(0, 12))


stmts = ["CREATE TABLE t (i INTEGER, r REAL, s TEXT, n NUMERIC, b BLOB, x, c TEXT COLLATE NOCASE, w TEXT COLLATE RTRIM);",
         "CREATE TABLE u (i INTEGER, r REAL, s TEXT, n NUMERIC, b BLOB, x, c TEXT COLLATE NOCASE, w TEXT COLLATE RTRIM);"]
for tab, cnt in (("t", 80), ("u", 40)):
    stmts.append(f"INSERT INTO {tab} VALUES " + ",".join(
        "(" + ", ".join(val() for _ in range(8)) + ")" for _ in range(cnt)) + ";")
COLS = ["i", "r", "s", "n", "b", "x", "c", "w"]
if INDEXED:
    stmts += [f"CREATE INDEX t_{c} ON t ({c});" for c in COLS]
LEFT = COLS + ["i + 0", "s || ''", "CAST(x AS TEXT)", "CAST(s AS INTEGER)", "-r", "1", "'3'", "NULL",
               "s COLLATE NOCASE", "c COLLATE BINARY", "w COLLATE NOCASE"]
for _ in range(300):
    left = random.choice(LEFT)
    right = random.choice(COLS + ["i * 1", "s || ''", "CAST(r AS TEXT)", "NULL", "x + 0", "s COLLATE NOCASE",
                                  "c COLLATE RTRIM", "upper(s)"])
    neg = random.choice(["", "NOT "])
    where = random.choice(["", " WHERE u.i > 3", " WHERE u.x IS NOT NULL", " WHERE u.s < 'b'"])
    if random.random() < 0.25:
        lst = ", ".join(random.choice([val(), "1 + 1", "'1' || '0'", "CAST(4 AS TEXT)"]) for _ in range(random.randint(8, 20)))
        q = random.choice([f"SELECT rowid, {left} {neg}IN ({lst}) FROM t;",
                           f"SELECT count(*) FROM t WHERE {left} {neg}IN ({lst});"])
    elif random.random() < 0.15:
        q = f"SELECT rowid, {left} {neg}IN (SELECT {right} FROM u WHERE u.i = t.i OR u.i > 8) FROM t;"
    elif INDEXED and random.random() < 0.6:
        col = random.choice(COLS + ["rowid"])
        q = random.choice([f"SELECT rowid, {col} FROM t WHERE {col} IN (SELECT {right} FROM u{where}) ORDER BY rowid;",
                           f"SELECT count(*), sum(rowid) FROM t WHERE {col} IN (SELECT {right} FROM u{where}) AND i IS NOT NULL;",
                           f"SELECT rowid FROM t WHERE {col} IN (SELECT {right} FROM u{where} LIMIT {random.randint(0, 5)}) ORDER BY rowid;"])
    else:
        q = random.choice([f"SELECT rowid, {left} {neg}IN (SELECT {right} FROM u{where}) FROM t;",
                           f"SELECT count(*) FROM t WHERE {left} {neg}IN (SELECT {right} FROM u{where});"])
    stmts.append(q)
out = subprocess.run([binary, "--json"], input="\n".join(stmts), capture_output=True, text=True).stdout.strip().split("\n")
db = sqlite3.connect(":memory:")
bad = 0
for st, line in zip(stmts, out):
    m = json.loads(line)
    if st.startswith("CREATE INDEX"):  # (the reference has none: sqlite3 answers some collated INs by a
        continue                       # BINARY index differently from a scan)
    try:
        got = [[{"blob": v.hex()} if isinstance(v, bytes) else v for v in r] for r in db.execute(st).fetchall()]
        mine = m.get("rows")
        if INDEXED and "ORDER BY" not in st and mine is not None:  # (sqlite may scan t through an index)
            got, mine = sorted(got, key=repr), sorted(mine, key=repr)
        if st.startswith("SELECT") and (not m.get("ok") or mine != got):
            bad += 1
            if bad < 4:
                print("DIFF", st, got[:8], str(m)[:300])
    except sqlite3.Error as e:
        if m.get("ok"):
            bad += 1
            print("SQLITE ERR", st, e, m)
print("queries", len(stmts), "outputs", len(out), "bad", bad)
