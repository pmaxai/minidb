#!/usr/bin/env python3
"""LIKE against sqlite3: patterns of ASCII and non-ASCII letters in both
cases, with '%' at either end or both (textutil.c like_plain compares those byte
by byte), '_' and '%' inside (the general matcher), over short texts with
accents and spaces; every row's answer in order. Then WHERE with LIKE and
NOT LIKE among other conditions on 6000 rows (scan_cc.c tests them block by
block), columns of texts, NOCASE and of no type, with ORDER BY and LIMIT.

  tools/probe_like.py [--bin B] [--seed S]
"""
import random, sqlite3, subprocess, json, sys

from probe_options import options

OPT = options()
binp = OPT.bin
r = random.Random(OPT.seed)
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
big = ["CREATE TABLE b (id INTEGER PRIMARY KEY, n INTEGER, v TEXT, x, w TEXT COLLATE NOCASE)"]
rows = []
for i in range(1, 6001):
    x = r.choice([str(r.randint(0, 999)), f"{r.randint(0, 99)}.5", "NULL", "x'6142'", q(rs(4)), q(rs(9))])
    rows.append(f"({i}, {r.randint(0, 50)}, {r.choice(['NULL', q(''), q(rs(r.randint(1, 30))), q(rs(12)), q(rs(9))])}, {x}, {q(rs(6))})")
big.append("INSERT INTO b VALUES " + ", ".join(rows))
if r.random() < 0.4: big.append("CREATE INDEX bn ON b (n)")
if r.random() < 0.3: big.append("CREATE INDEX bw ON b (w)")
for st in big: db.execute(st)
def term():
    c = r.choice(["v", "v", "x", "w"])
    return r.choice([f"{c} {r.choice(['', '', 'NOT '])}LIKE {q(r.choice(pats))}"] * 5 + [f"n < {r.randint(0, 50)}", f"n = {r.randint(0, 50)}", "v IS NOT NULL", f"length(v) > {r.randint(0, 9)}", f"w = {q(rs(1))}", f"v GLOB {q('*' + rs(1) + '*')}"])
bqs = []
for _ in range(400):
    w = " AND ".join(term() for _ in range(r.choice([1, 1, 2, 3])))
    if r.random() < 0.1: w = f"({w}) OR n = 3"
    bqs.append(r.choice([f"SELECT count(*), sum(id) FROM b WHERE {w}", f"SELECT id FROM b WHERE {w} ORDER BY id{r.choice(['', ' DESC'])} LIMIT {r.choice([1, 20, 5000])}",
                         f"SELECT n, count(*) FROM b WHERE {w} GROUP BY n ORDER BY n", f"SELECT id, v FROM b WHERE {w} ORDER BY n DESC, id LIMIT 30", f"SELECT id FROM b WHERE {w} ORDER BY id LIMIT 9 OFFSET 3",
                         f"SELECT count(*) FROM b JOIN s ON s.rowid = b.n + 1 WHERE {w.replace('v ', 'b.v ').replace('(v)', '(b.v)')}"]))
stmts = ["CREATE TABLE s (v TEXT)", "INSERT INTO s VALUES " + ", ".join("(" + q(x) + ")" for x in strs)]
qs = [f"SELECT rowid, v LIKE {q(p)} FROM s ORDER BY rowid" for p in pats]
out = subprocess.run([binp, '--json'], input=";\n".join(stmts + qs + big + bqs) + ";\n", capture_output=True, text=True).stdout.strip().split('\n')
bad = 0
for st, o in list(zip(qs, out[2:])) + list(zip(bqs, out[2 + len(qs) + len(big):])):
    ref = [list(x) for x in db.execute(st).fetchall()]
    got = json.loads(o).get('rows')
    if got != ref:
        bad += 1
        if bad < 4: print('BAD', st, [g for g, f in zip(got, ref) if g != f][:3], [f for g, f in zip(got, ref) if g != f][:3])
print(len(qs), 'patterns x', len(strs), 'texts:', bad, 'bad')
sys.exit(1 if bad else 0)
