#!/usr/bin/env python3
"""GROUP BY output order probe against Python's sqlite3: without ORDER BY
SQLite returns groups in ascending GROUP BY order (NULLs first, then
numbers, text, blobs), so LIMIT picks the smallest keys. Random tables with
mixed types, one- and two-column keys, expressions, HAVING, LIMIT/OFFSET
and joins, ORDER BY with ties (SQLite's groups come in descending order
for one GROUP BY term, a sorter and one DESC ORDER BY term); outputs
compared in order.
Usage: tools/probe_group_order.py [--bin B] [--seed S]"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options()

random.seed(OPT.seed)
binary = OPT.bin


def val():
    k = random.randint(0, 6)
    if k == 0:
        return "NULL"
    if k == 1:
        return str(random.randint(-3, 5))
    if k == 2:
        return str(random.randint(-3, 5) / 2)
    if k == 3:
        return "'" + random.choice(["a", "B", "b", "10", "9", "", "ab"]) + "'"
    if k == 4:
        return "x'" + random.choice(["00", "61", "7a"]) + "'"
    return str(random.randint(0, 3))


stmts = ["CREATE TABLE t (k, j INTEGER, s TEXT, v REAL);", "CREATE TABLE w (k, n);"]
rows = []
for i in range(60):
    rows.append(f"({val()}, {random.randint(0, 4)}, '{random.choice('xyzXY')}', {random.randint(0, 9) / 4})")
stmts.append("INSERT INTO t VALUES " + ",".join(rows) + ";")
stmts.append("INSERT INTO w VALUES " + ",".join(f"({val()}, {i})" for i in range(30)) + ";")
if random.random() < 0.5:
    stmts.append("CREATE INDEX t_j ON t(j);")  # SQLite groups by walking it: ascending groups
KEYS = ["k", "j", "s", "k, j", "j, s", "s, k", "j % 2", "upper(s)", "v > 1", "typeof(k)", "k || ''", "-j"]
AGGS = ["count(*)", "sum(j)", "group_concat(s)", "min(v)", "max(k)", "avg(v)"]
for _ in range(300):
    key = random.choice(KEYS)
    tail = random.choice(["", " LIMIT 3", " LIMIT 2 OFFSET 1", " HAVING count(*) > 1", " HAVING count(*) > 1 LIMIT 2"])
    where = random.choice(["", " WHERE j > 1", " WHERE k IS NOT NULL"])
    order = random.choice(["", "", " ORDER BY 2", " ORDER BY 2 DESC", " ORDER BY 2 DESC, 1",
                           " ORDER BY count(*) DESC", " ORDER BY 2 DESC LIMIT 3", " ORDER BY 2 LIMIT 2"])
    if order:
        tail = order if "LIMIT" in order else order + random.choice(["", " LIMIT 4"])
        if "HAVING" in tail:
            tail = tail.replace(" HAVING", "")
    if random.random() < 0.2:
        stmts.append(f"SELECT t.k, count(*), sum(n) FROM t JOIN w ON w.k = t.k GROUP BY t.k{tail};")
    else:
        stmts.append(f"SELECT {key}, {random.choice(AGGS)} FROM t{where} GROUP BY {key}{tail};")
out = subprocess.run([binary, "--json"], input="\n".join(stmts), capture_output=True, text=True).stdout.strip().split("\n")
db = sqlite3.connect(":memory:")
bad = 0
for st, line in zip(stmts, out):
    m = json.loads(line)
    try:
        got = [list(r) for r in db.execute(st).fetchall()]
        got = [[x.hex() if isinstance(x, bytes) else x for x in r] for r in got]
        mine = m.get("rows")
        if mine is not None:
            mine = [[x.get("blob", x) if isinstance(x, dict) else x for x in r] for r in mine]
        if st.startswith("SELECT") and (not m.get("ok") or mine != got):
            # reals: compare loosely
            same = m.get("ok") and len(mine) == len(got) and all(
                len(a) == len(b) and all(x == y or (isinstance(x, float) and isinstance(y, (int, float)) and
                                                     abs(x - y) <= 1e-9 * max(1, abs(y))) for x, y in zip(a, b))
                for a, b in zip(mine, got))
            if not same:
                bad += 1
                if bad < 4:
                    print("DIFF", st, got[:6], str(m)[:300])
    except sqlite3.Error as e:
        if m.get("ok"):
            bad += 1
            print("SQLITE ERR", st, e, m)
print("queries", len(stmts), "outputs", len(out), "bad", bad)
sys.exit(1 if bad else 0)
