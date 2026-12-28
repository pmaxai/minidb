#!/usr/bin/env python3
"""Randomized probe against Python's sqlite3 (SPEC hard rule 2): range terms (BETWEEN, <, <=, >, >=, NOT BETWEEN) on rowid and indexed
columns, and ORDER BY … LIMIT/OFFSET (key sequences must equal SQLite's).
Each query runs twice so column indexes get built (they are built when
wanted twice). Prints the differing statements and a summary line.
    python3 tools/probe_range.py [--bin B] [--seed S]   (default ./minidb)
"""
import sqlite3, subprocess, json, sys, random

from probe_options import options

OPT = options(seed=7)
r = random.Random(OPT.seed)
def val(): return r.choice(["NULL", str(r.randint(-5, 40)), f"'{r.randint(0,40)}'", f"{r.randint(0,40)}.5", f"'w{r.randint(0,9)}'", "x'01'"])
setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, v REAL, s TEXT, b, n NUMERIC);",
         "CREATE INDEX t_g ON t(g);", "CREATE INDEX t_v ON t(v, s);", "CREATE INDEX t_gv ON t(g, v);", "CREATE INDEX t_s ON t(s);", "CREATE INDEX t_b ON t(b);", "CREATE INDEX t_n ON t(n);"]
setup.append("INSERT INTO t VALUES " + ",".join(f"({i*3}, {val()}, {val()}, {val()}, {val()}, {val()})" for i in range(1, 251)) + ";")
cols = ["id", "rowid", "g", "v", "s", "b", "n"]
consts = ["10", "10.5", "'10'", "'abc'", "NULL", "-3", "'w5'", "CAST(12 AS TEXT)", "CAST('7' AS INTEGER)", "x'01'", "1e1", "300"]
qs = []
for _ in range(120):
    c = r.choice(cols); k1, k2 = r.choice(consts), r.choice(consts)
    form = r.randrange(6)
    if form == 0: w = f"{c} BETWEEN {k1} AND {k2}"
    elif form == 1: w = f"{c} NOT BETWEEN {k1} AND {k2}"
    elif form == 2: w = f"{c} {r.choice(['<','<=','>','>='])} {k1}"
    elif form == 3: w = f"{k1} {r.choice(['<','<=','>','>='])} {c}"
    elif form == 4: w = f"{c} > {k1} AND {c} < {k2}"
    else: w = f"{c} >= {k1} AND g = {r.randint(0,40)}"
    qs.append(f"SELECT id FROM t WHERE {w};")
orders = ["g", "g, id", "v", "v, s", "v, s, id", "v, id", "s", "id", "rowid", "b", "n, id", "g DESC", "1", "x", "2, 1", "v NULLS LAST", "g NULLS FIRST, id"]
for _ in range(150):
    c = r.choice(cols); k1 = r.choice(consts); o = r.choice(orders)
    w = r.choice(["", f" WHERE {c} > {k1}", f" WHERE {c} BETWEEN {k1} AND {r.choice(consts)}", f" WHERE {c} = {k1}", f" WHERE g > 3 AND {c} <= {k1}"])
    lim = r.choice([" LIMIT 5", " LIMIT 1", " LIMIT 7 OFFSET 3", " LIMIT 0", " LIMIT -1", " LIMIT 3 OFFSET 400", ""])
    qs.append(f"SELECT id, g AS x, v, s, b, n FROM t{w} ORDER BY {o}{lim};")
qs += ["SELECT id, v FROM t WHERE v > 5 ORDER BY v, id LIMIT 10;", "SELECT count(*), sum(g) FROM t WHERE v BETWEEN 3 AND 20;",
       "SELECT group_concat(id) FROM (SELECT id FROM t WHERE id > 600 ORDER BY id);", "SELECT id FROM t WHERE rowid < 30 ORDER BY id DESC;"]
changes = ["DELETE FROM t WHERE id % 7 = 0;", "INSERT INTO t VALUES (1, 5, 5.5, 'w1', 2, 3), (2000, 6, 7, 'x', 1, 1);", "UPDATE t SET v = v + 1 WHERE id % 5 = 0;"]
script = setup[:]
for q in qs: script += [q, q]
for ch in changes:
    script.append(ch)
    for q in qs: script += [q, q]
db = sqlite3.connect(":memory:")
exp = []
for s in script:
    try: exp.append([list(x) for x in db.execute(s.rstrip(";")).fetchall()])
    except Exception as e: exp.append("ERR " + str(e))
out = subprocess.run([OPT.bin, "--json"], input="\n".join(script), capture_output=True, text=True).stdout.splitlines()
def nv(x):
    if isinstance(x, (bytes, bytearray)): return {"blob": x.hex()}
    if isinstance(x, bool): return x
    if isinstance(x, (int, float)): return float(x)
    return x
def norm(rs): return [[nv(x) for x in row] for row in rs]
KEY = {"g": 1, "x": 1, "1": 0, "id": 0, "rowid": 0, "v": 2, "s": 3, "b": 4, "n": 5, "2": 1}
def keys(s, rows):
    o = s.split("ORDER BY ")[1].split(" LIMIT")[0].rstrip(";")
    idx = [KEY[t.strip().split()[0]] for t in o.split(",")]
    if o.strip() == "1": idx = [0]
    return [[nv(r[i]) for i in idx] for r in rows]
bad = 0; nonempty = 0
for s, e, o in zip(script, exp, out):
    j = json.loads(o)
    if not j.get("ok"):
        if not isinstance(e, str): bad += 1; print("ERR", s, j)
        continue
    if s.startswith("SELECT"):
        g = j.get("rows", [])
        nonempty += bool(e)
        if "ORDER BY" in s and not s.startswith("SELECT id, g AS x"):
            if norm(g) != norm(e): bad += 1; print("DIFF", s, g[:4], e[:4])
            continue
        if "ORDER BY" in s:
            okk = keys(s, g) == keys(s, e)
            if " LIMIT" not in s: okk = okk and sorted(map(repr, norm(g))) == sorted(map(repr, norm(e)))
            if not okk: bad += 1; print("DIFF", s, keys(s, g)[:6], keys(s, e)[:6])
            continue
        g, e = sorted(norm(g), key=repr), sorted(norm(e), key=repr)
        if g != e:
            bad += 1; print("DIFF", s, len(g), len(e), g[:4], e[:4])
print("statements", len(script), "outputs", len(out), "nonempty", nonempty, "bad", bad)
sys.exit(1 if bad else 0)
