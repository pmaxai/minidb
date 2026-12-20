#!/usr/bin/env python3
"""Conflict resolution (lang_conflict.html) against Python's sqlite3:
random INSERT/UPDATE with OR FAIL (rows before the failing one stay), OR
ROLLBACK (an open transaction is rolled back), OR ABORT / IGNORE /
REPLACE, plain statements, DELETE, BEGIN/COMMIT/ROLLBACK, over a table
with INTEGER PRIMARY KEY, UNIQUE, NOT NULL and CHECK; after every
statement the error/no error and the whole table. Exit 1 on a
difference.

usage: tools/probe_conflict.py [SEED] [BIN]"""
import json
import random
import sqlite3
import subprocess
import sys

seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
binary = sys.argv[2] if len(sys.argv) > 2 else "./minidb"
r = random.Random(seed)
setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INT UNIQUE, b INT NOT NULL, c INT CHECK (c < 50));"]
stmts = []
in_txn = False
for _ in range(400):
    k = r.random()
    mode = r.choice(["", "OR FAIL ", "OR ROLLBACK ", "OR ABORT ", "OR IGNORE ", "OR REPLACE "])
    if k < 0.08:
        stmts.append("BEGIN;" if not in_txn else r.choice(["COMMIT;", "ROLLBACK;"])); in_txn = not in_txn
    elif k < 0.5:
        rows = ", ".join(f"({r.choice(['NULL', str(r.randint(1, 30))])}, {r.randint(0, 15)}, {r.choice(['NULL', str(r.randint(0, 9))])}, {r.randint(0, 60)})" for _ in range(r.randint(1, 4)))
        stmts.append(f"INSERT {mode}INTO t VALUES {rows};")
    elif k < 0.8:
        stmts.append(f"UPDATE {mode}t SET a = a + {r.randint(-3, 3)}{r.choice(['', ', c = c + 5', ', b = NULL'])} WHERE id % {r.randint(1, 3)} = 0;")
    else:
        stmts.append(f"DELETE FROM t WHERE a > {r.randint(5, 15)};")
    stmts.append("SELECT * FROM t ORDER BY id;")
inp = "\n".join(setup + stmts) + "\n"
out = subprocess.run([binary, "--json"], input=inp, capture_output=True, text=True).stdout.splitlines()[len(setup):]
db = sqlite3.connect(":memory:", isolation_level=None)
for s in setup: db.execute(s)
bad = 0
for s, o in zip(stmts, out):
    g = json.loads(o)
    try: want = [list(x) for x in db.execute(s.rstrip(";"))]; ok = True
    except sqlite3.Error as e: want, ok = str(e), False
    if ok != g["ok"] or (ok and "rows" in g and want != g["rows"]):
        bad += 1
        if bad <= 3: print("DIFF", s, "\n  sqlite", want, "\n  minidb", g)
print("statements", len(stmts), "bad", bad)
sys.exit(1 if bad else 0)
