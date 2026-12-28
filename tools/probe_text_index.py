#!/usr/bin/env python3
"""Column-index lookups on text and blob keys of 0-12 bytes (shared 7-byte
prefixes, NUL bytes, UTF-8): =, <, >, <=, >= and ORDER BY ... LIMIT with an
index, against sqlite3; prints the differing queries.

usage: python3 tools/probe_text_index.py [--bin B] [--seed S]"""
import random, sqlite3, subprocess, json, sys

from probe_options import options

OPT = options(seed=3)
r = random.Random(OPT.seed)
alpha = ['a', 'b', '\x00', 'é']
vals = set()
for _ in range(400):
    n = r.choice([0,1,2,5,6,7,8,9,12])
    vals.add(''.join(r.choice(alpha) for _ in range(n)))
vals = sorted(vals)
def lit(s, blob=False):
    h = s.encode().hex()
    return f"X'{h}'" if blob else f"CAST(X'{h}' AS TEXT)"
stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, v);"]
rows = []
for i in range(3000):
    s = r.choice(vals); blob = r.random() < 0.2
    rows.append((i, s, blob))
for k in range(0, len(rows), 500):
    stmts.append("INSERT INTO t VALUES " + ", ".join(f"({i}, {lit(s, b)})" for i, s, b in rows[k:k+500]) + ";")
stmts.append("CREATE INDEX t_v ON t (v);")
qs = []
for _ in range(300):
    s = r.choice(vals); b = r.random() < 0.2
    op = r.choice(['=', '<', '>', '<=', '>='])
    qs.append(f"SELECT count(*), sum(id) FROM t WHERE v {op} {lit(s, b)};")
    qs.append(f"SELECT id FROM t WHERE v = {lit(s, b)} ORDER BY v, id LIMIT 3;")
binp = OPT.bin
out = subprocess.run([binp, "--json"], input="\n".join(stmts + qs) + "\n", capture_output=True, text=True).stdout.splitlines()[len(stmts):]
c = sqlite3.connect(":memory:")
for st in stmts: c.execute(st.rstrip(';'))
bad = 0
for q, line in zip(qs, out):
    exp = [list(x) for x in c.execute(q.rstrip(';')).fetchall()]
    got = json.loads(line).get("rows")
    if exp != got:
        bad += 1
        if bad < 5: print(q[:120], exp, got)
print(len(qs), "queries", bad, "bad")
sys.exit(1 if bad else 0)
