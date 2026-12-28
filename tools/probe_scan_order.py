#!/usr/bin/env python3
"""Scan order probe against Python's sqlite3: SQLite returns a table's rows
in rowid order when nothing else orders them, so queries without ORDER BY
(plain SELECT, LIMIT, group_concat, bare columns of aggregates) depend on
it. Random explicit rowids (smaller ones too), INSERT OR REPLACE, UPDATE of
the rowid and DELETE, partly inside transactions (some rolled back), on an
INTEGER PRIMARY KEY table and a rowid table; outputs compared in order.
Usage: tools/probe_scan_order.py [--bin B] [--seed S]"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options()

random.seed(OPT.seed)
binary = OPT.bin
stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT);",
         "CREATE TABLE u (a INTEGER, b TEXT);"]
QUERIES = ["SELECT * FROM t;", "SELECT id, a FROM t LIMIT 3;", "SELECT group_concat(id) FROM t;",
           "SELECT rowid, * FROM u;", "SELECT group_concat(rowid || ':' || a) FROM u;",
           "SELECT a, b FROM t WHERE a > 5 LIMIT 4;", "SELECT max(a), id FROM t;",
           "SELECT b, group_concat(id) FROM t GROUP BY b;", "SELECT * FROM u LIMIT 2 OFFSET 1;"]
in_txn = False
for _ in range(400):
    k = random.random()
    rid = random.randint(1, 60)
    if k < 0.2:
        stmts.append(f"INSERT OR IGNORE INTO t VALUES ({rid}, {random.randint(0, 9)}, 'b{random.randint(0, 3)}');")
    elif k < 0.3:
        stmts.append(f"INSERT OR REPLACE INTO t VALUES ({rid}, {random.randint(0, 9)}, 'r{random.randint(0, 3)}');")
    elif k < 0.38:
        stmts.append(f"INSERT INTO t (a, b) VALUES ({random.randint(0, 9)}, 'n');")
    elif k < 0.48:
        stmts.append(f"INSERT OR REPLACE INTO u (rowid, a, b) VALUES ({rid}, {random.randint(0, 9)}, 'u');")
    elif k < 0.53:
        stmts.append(f"UPDATE OR IGNORE t SET id = id + {random.randint(-20, 20)} WHERE a = {random.randint(0, 9)};")
    elif k < 0.57:
        stmts.append(f"UPDATE OR REPLACE u SET rowid = {rid} WHERE a = {random.randint(0, 9)};")
    elif k < 0.62:
        stmts.append(f"DELETE FROM t WHERE a = {random.randint(0, 9)};")
    elif k < 0.66 and not in_txn:
        stmts.append("BEGIN;")
        in_txn = True
    elif k < 0.70 and in_txn:
        stmts.append(random.choice(["COMMIT;", "ROLLBACK;"]))
        in_txn = False
    else:
        stmts.append(random.choice(QUERIES))
if in_txn:
    stmts.append("COMMIT;")
stmts += QUERIES
out = subprocess.run([binary, "--json"], input="\n".join(stmts), capture_output=True, text=True).stdout.strip().split("\n")
db = sqlite3.connect(":memory:", isolation_level=None)
bad = 0
for st, line in zip(stmts, out):
    m = json.loads(line)
    try:
        rows = [list(r) for r in db.execute(st).fetchall()]
        if st.startswith("SELECT") and (not m.get("ok") or m["rows"] != rows):
            bad += 1
            if bad < 4:
                print("DIFF", st, rows[:6], str(m)[:300])
        elif not m.get("ok"):
            bad += 1
            print("ERR", st, m)
    except sqlite3.Error as e:
        if m.get("ok"):
            bad += 1
            print("SQLITE ERR", st, e, m)
print("statements", len(stmts), "outputs", len(out), "bad", bad)
sys.exit(1 if bad else 0)
