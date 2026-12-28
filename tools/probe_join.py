#!/usr/bin/env python3
"""Randomized probe against Python's sqlite3 (SPEC hard rule 2): joins (INNER/LEFT/comma/CROSS) whose levels use rowid, INTEGER PRIMARY
KEY or column-index lookups, mixed affinities, NULL keys, rowid ranges.
Each query runs twice so column indexes get built (they are built when
wanted twice). Prints the differing statements and a summary line.
    python3 tools/probe_join.py [--bin B] [--seed S]   (default ./minidb)
"""
import sqlite3, subprocess, json, sys, random

from probe_options import options

OPT = options(seed=3)
r = random.Random(OPT.seed)
setup = ["CREATE TABLE a (id INTEGER PRIMARY KEY, g INTEGER, s TEXT, x);",
         "CREATE TABLE b (id INTEGER PRIMARY KEY, aid INTEGER, t TEXT, y REAL);",
         "CREATE TABLE c (k TEXT, v INTEGER, z);",
         "CREATE INDEX b_aid ON b(aid);", "CREATE INDEX c_k ON c(k);", "CREATE INDEX c_v ON c(v, k);", "CREATE INDEX a_s ON a(s);"]
def val(): return r.choice(["NULL", str(r.randint(0, 30)), f"'{r.randint(0,30)}'", f"{r.randint(0,30)}.0", f"'w{r.randint(0,9)}'", f"{r.randint(0,30)}.5"])
rows_a = [f"({i}, {r.randint(0,40)}, {val()}, {val()})" for i in range(1, 301)]
rows_b = [f"({i*2}, {val()}, {val()}, {val()})" for i in range(1, 401)]
rows_c = [f"({val()}, {val()}, {val()})" for i in range(1, 301)]
setup += ["INSERT INTO a VALUES " + ",".join(rows_a) + ";", "INSERT INTO b VALUES " + ",".join(rows_b) + ";", "INSERT INTO c VALUES " + ",".join(rows_c) + ";"]
qs = [
 "SELECT a.id, b.id FROM a JOIN b ON b.aid = a.id;",
 "SELECT a.id, b.id FROM a JOIN b ON a.id = b.aid WHERE a.id BETWEEN 10 AND 60;",
 "SELECT a.id, b.id FROM b JOIN a ON a.id = b.aid;",
 "SELECT a.id, b.id FROM b LEFT JOIN a ON a.id = b.aid;",
 "SELECT a.id, b.id FROM a LEFT JOIN b ON b.aid = a.id AND b.y > 3;",
 "SELECT a.id, c.v FROM a JOIN c ON c.k = a.s;",
 "SELECT a.id, c.v FROM a JOIN c ON c.k = a.g;",
 "SELECT a.id, c.v FROM a JOIN c ON c.v = a.s;",
 "SELECT a.id, c.v FROM a JOIN c ON c.v = a.x;",
 "SELECT a.id, c.k FROM a JOIN c ON c.k = a.x;",
 "SELECT a.id, b.id FROM a, b WHERE b.id = a.g * 2;",
 "SELECT a.id, b.id FROM a, b WHERE b.id = a.x;",
 "SELECT a.id, b.id FROM a, b WHERE a.id = b.aid AND a.id > 250;",
 "SELECT a.id, b.id FROM a, b WHERE 280 <= a.id AND a.id = b.aid;",
 "SELECT a.id, b.id FROM a, b WHERE a.id < 20 AND b.aid = a.id;",
 "SELECT count(*), sum(b.y) FROM a JOIN b ON b.aid = a.id JOIN c ON c.v = a.g WHERE a.id BETWEEN 5 AND 200;",
 "SELECT a.id, b.id, c.k FROM a JOIN b ON b.aid = a.id LEFT JOIN c ON c.v = b.id;",
 "SELECT a.id FROM a JOIN b ON b.id = a.id WHERE a.id = 40;",
 "SELECT a.id FROM a JOIN b ON b.id = '40' AND a.id = 7;",
 "SELECT a.id, b.id FROM a JOIN b ON b.id = a.id WHERE a.id BETWEEN '10' AND '30';",
 "SELECT a.id, b.id FROM a JOIN b ON b.id = a.id WHERE a.id BETWEEN NULL AND 30;",
 "SELECT a.id, b.id FROM a JOIN b ON b.id = a.id WHERE a.id > 290.5;",
 "SELECT a.id, b.id FROM a JOIN b ON b.id = a.id WHERE a.id NOT BETWEEN 10 AND 290;",
 "SELECT a.id, (SELECT count(*) FROM b JOIN c ON c.v = b.aid WHERE b.aid = a.id) FROM a WHERE a.id < 50;",
 "SELECT a.id, b.id FROM a JOIN b ON b.aid = CAST(a.s AS INTEGER) WHERE a.id < 100;",
 "SELECT a.id, c.v FROM a JOIN c ON c.k = CAST(a.g AS TEXT);",
 "SELECT a.id, c.v FROM a JOIN c ON c.k = 'w3';",
 "SELECT a.id, c.v FROM a CROSS JOIN c WHERE c.k = a.s AND a.id < 100;",
]
changes = ["DELETE FROM b WHERE id % 6 = 0;", "INSERT INTO b VALUES (-4, 3, 'q', 1.5), (1001, 5, 'r', 2);", "UPDATE c SET k = 'w1' WHERE rowid % 3 = 0;", "INSERT OR REPLACE INTO a VALUES (10, 7, 'w1', 3);"]
script = setup[:]
for q in qs: script += [q, q]
for ch in changes:
    script.append(ch)
    for q in qs: script += [q, q]
db = sqlite3.connect(":memory:")
exp = []
for s in script:
    try:
        exp.append(sorted([list(x) for x in db.execute(s.rstrip(";")).fetchall()], key=repr))
    except Exception as e:
        exp.append("ERR " + str(e))
out = subprocess.run([OPT.bin, "--json"], input="\n".join(script), capture_output=True, text=True).stdout.splitlines()
def norm(rs): return [[float(x) if isinstance(x,(int,float)) else x for x in row] for row in rs]
bad = 0
for s, e, o in zip(script, exp, out):
    j = json.loads(o)
    if not j.get("ok"):
        if not isinstance(e, str): bad += 1; print("ERR", s, j)
        continue
    if s.startswith("SELECT"):
        g = sorted(j.get("rows", []), key=repr)
        if norm(g) != norm(e):
            bad += 1; print("DIFF", s, len(g), len(e), g[:5], e[:5])
print("statements", len(script), "outputs", len(out), "bad", bad)
sys.exit(1 if bad else 0)
