#!/usr/bin/env python3
"""Comparisons across column affinities (INTEGER, REAL, NUMERIC, TEXT, BLOB,
none) and value kinds (integers, integral reals, numeric text, blobs, big
integers near 2^53 and 2^63), as =, <, IS, BETWEEN and in sum(), in
minidb and in sqlite3 (SPEC hard rule 2); prints the differing queries.

usage: python3 tools/probe_cmp_affinity.py [--bin B] [--seed S]"""
import random, sqlite3, subprocess, json, sys

from probe_options import options

OPT = options(seed=11)
r = random.Random(OPT.seed)
types = ["INTEGER", "REAL", "NUMERIC", "TEXT", "BLOB", ""]
vals = ["NULL", "1", "1.0", "2", "1.5", "-3", "'1'", "'1.0'", "' 2'", "'abc'", "X'31'", "9007199254740993", "9007199254740992.0", "9223372036854775807", "9.3e18", "'9007199254740993'", "0", "-0.0", "1e308", "'1e3'"]
stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, " + ", ".join(f"c{i} {ty}" for i, ty in enumerate(types)) + ");"]
for k in range(40):
    stmts.append("INSERT INTO t VALUES (NULL, " + ", ".join(r.choice(vals) for _ in types) + ");")
qs = []
ops = ["=", "<", "<=", ">", ">=", "!=", "IS", "IS NOT"]
for _ in range(1500):
    a = f"c{r.randrange(len(types))}"
    b = r.choice([f"c{r.randrange(len(types))}", r.choice(vals)])
    op = r.choice(ops)
    k = r.random()
    if k < 0.6: qs.append(f"SELECT id FROM t WHERE {a} {op} {b} ORDER BY id;")
    elif k < 0.8: qs.append(f"SELECT id FROM t WHERE {a} BETWEEN {r.choice(vals)} AND {r.choice(vals)} ORDER BY id;")
    else: qs.append(f"SELECT count(*), sum({a} {op} {b}) FROM t;")
binp = OPT.bin
out = subprocess.run([binp, "--json"], input="\n".join(stmts + qs) + "\n", capture_output=True, text=True).stdout.splitlines()[len(stmts):]
c = sqlite3.connect(":memory:")
for st in stmts: c.execute(st.rstrip(';'))
bad = 0
for q, line in zip(qs, out):
    try: exp = [list(x) for x in c.execute(q.rstrip(';')).fetchall()]; eok = True
    except Exception as e: exp, eok = str(e), False
    d = json.loads(line)
    if d["ok"] != eok or (eok and d["rows"] != exp):
        bad += 1
        if bad < 6: print(q, exp, line[:200])
print(len(qs), "queries", bad, "bad")
sys.exit(1 if bad else 0)
