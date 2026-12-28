#!/usr/bin/env python3
"""ORDER BY … DESC probe against Python's sqlite3, rows compared in order:
with an index (or the rowid) giving the order, SQLite walks it backwards,
so ties come last rowid first; minidb's backward scans (Scan.reverse) must
give the same rows, with and without LIMIT/OFFSET and WHERE terms that
use an index, a range or the rowid. Queries whose order SQLite leaves to
its sorter (no usable index) are compared too.
Usage: tools/probe_desc.py [--bin B] [--seed S]"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options()

random.seed(OPT.seed)
binary = OPT.bin
stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c REAL);",
         "CREATE TABLE u (a INTEGER, b TEXT);"]
vals = []
for i in range(1, 301):
    a = "NULL" if random.random() < 0.05 else str(random.randint(0, 20))
    vals.append(f"({i * 2}, {a}, '{random.choice('xyz')}{random.randint(0, 3)}', {random.randint(0, 40) / 4})")
stmts.append("INSERT INTO t VALUES " + ",".join(vals) + ";")
stmts.append("INSERT INTO u VALUES " + ",".join(f"({random.randint(0, 9)}, 'u{i}')" for i in range(200)) + ";")
stmts += ["CREATE INDEX t_a ON t(a);", "CREATE INDEX t_bc ON t(b, c);", "CREATE INDEX u_a ON u(a);"]
for _ in range(300):
    tail = random.choice(["", " LIMIT 5", " LIMIT 7 OFFSET 3", " LIMIT 1", " LIMIT 0"])
    q = random.choice([
        "SELECT id, a FROM t ORDER BY a DESC{tail};",
        "SELECT id FROM t ORDER BY id DESC{tail};",
        "SELECT rowid, a FROM u ORDER BY a DESC{tail};",
        "SELECT rowid FROM u ORDER BY rowid DESC{tail};",
        "SELECT id, a FROM t WHERE a = {k} ORDER BY a DESC{tail};",
        "SELECT id, a FROM t WHERE a > {k} ORDER BY a DESC{tail};",
        "SELECT id, b, c FROM t ORDER BY b DESC, c DESC{tail};",
        "SELECT id, b FROM t ORDER BY b DESC{tail};",
        "SELECT id FROM t WHERE id > {k2} ORDER BY id DESC{tail};",
        "SELECT id, a FROM t WHERE id BETWEEN {k2} AND {k3} ORDER BY id DESC{tail};",
        "SELECT id, a FROM t ORDER BY a DESC NULLS LAST{tail};",
        "SELECT id, a FROM t ORDER BY a DESC NULLS FIRST{tail};",
        "SELECT id, a FROM t WHERE a IN ({k}, {k3}) ORDER BY a DESC{tail};",
    ]).format(tail=tail, k=random.randint(0, 20), k2=random.randint(0, 600), k3=random.randint(0, 600))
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
sys.exit(1 if bad else 0)
