#!/usr/bin/env python3
"""LIKE against sqlite3: patterns of ASCII and non-ASCII letters in both
cases, with '%' at either end or both (textutil.c like_simple compares
those byte by byte), '_' and '%' inside (the general matcher), over short
texts with accents and spaces; every row's answer in order.

  tools/probe_like.py BIN [SEED]
"""
import random, sqlite3, subprocess, json, sys
binp = sys.argv[1]
r = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
alpha = ['a', 'B', 'c', 'A', 'b', ' ', 'é', 'É', 'z', '1', '\u00e4']
def rs(n): return ''.join(r.choice(alpha) for _ in range(n))
pats, strs = [], []
for _ in range(300):
    core = rs(r.randint(0, 4))
    kind = r.randint(0, 6)
    p = [core, core + '%', '%' + core, '%' + core + '%', core + '_', '%', '%%' + core][kind]
    if r.random() < 0.1: p = p.replace('a', '_', 1)
    pats.append(p)
for _ in range(60): strs.append(rs(r.randint(0, 7)))
db = sqlite3.connect(':memory:')
db.execute("CREATE TABLE s (v TEXT)"); db.executemany("INSERT INTO s VALUES (?)", [(x,) for x in strs])
def q(x): return "'" + x.replace("'", "''") + "'"
stmts = ["CREATE TABLE s (v TEXT)", "INSERT INTO s VALUES " + ", ".join("(" + q(x) + ")" for x in strs)]
qs = [f"SELECT rowid, v LIKE {q(p)} FROM s ORDER BY rowid" for p in pats]
out = subprocess.run([binp, '--json'], input=";\n".join(stmts + qs) + ";\n", capture_output=True, text=True).stdout.strip().split('\n')
bad = 0
for st, o in zip(qs, out[2:]):
    ref = [list(x) for x in db.execute(st).fetchall()]
    got = json.loads(o).get('rows')
    if got != ref:
        bad += 1
        if bad < 4: print('BAD', st, [g for g, f in zip(got, ref) if g != f][:3], [f for g, f in zip(got, ref) if g != f][:3])
print(len(qs), 'patterns x', len(strs), 'texts:', bad, 'bad')
