#!/usr/bin/env python3
"""Aggregates (count, sum, total, avg, min, max, group_concat, DISTINCT)
over small tables of mixed values (integer overflow, 1 vs 1.0 vs '1',
blobs, NULLs), grouped and not, plus DISTINCT and ORDER BY over them,
against sqlite3. usage: python3 tools/probe_aggregates.py [--bin B] [--seed S]"""
import random, sqlite3, subprocess, json, sys, math

from probe_options import options

OPT = options(seed=13)
r = random.Random(OPT.seed)
vals = ["NULL", "1", "1.0", "2", "-3", "2.5", "'1'", "'a'", "'B'", "X'01'", "9223372036854775807", "-9223372036854775808", "4611686018427387904", "1e308", "-1e308", "0.1", "''", "'1.0'"]
binp = OPT.bin
qs = []; setups = []
for t in range(60):
    n = r.randint(0, 6)
    rows = [r.choice(vals) for _ in range(n)]
    tname = f"g{t}"
    setups.append(f"CREATE TABLE {tname} (k INT, v);")
    for i, v in enumerate(rows):
        setups.append(f"INSERT INTO {tname} VALUES ({r.randint(0, 2)}, {v});")
    for f in ["count(v)", "count(DISTINCT v)", "sum(v)", "total(v)", "avg(v)", "min(v)", "max(v)", "group_concat(v)", "group_concat(DISTINCT v)", "sum(DISTINCT v)", "avg(DISTINCT v)"]:
        qs.append(f"SELECT {f} FROM {tname};")
        qs.append(f"SELECT k, {f} FROM {tname} GROUP BY k ORDER BY k;")
    qs.append(f"SELECT DISTINCT v FROM {tname} ORDER BY v;")
    qs.append(f"SELECT v FROM {tname} ORDER BY v DESC, rowid;")
out = subprocess.run([binp, "--json"], input="\n".join(setups + qs) + "\n", capture_output=True, text=True).stdout.splitlines()[len(setups):]
c = sqlite3.connect(":memory:")
for s in setups: c.execute(s.rstrip(';'))
def norm(x):
    if isinstance(x, bytes): return {"blob": x.hex()}
    if isinstance(x, float): return "%.12e" % (x + 0.0)
    return x
bad = 0
for q, line in zip(qs, out):
    try: exp = [[norm(x) for x in row] for row in c.execute(q.rstrip(';')).fetchall()]; eok = True
    except Exception as ex: exp, eok = str(ex), False
    d = json.loads(line)
    got = [[norm(x) for x in row] for row in d["rows"]] if d["ok"] else d["error"]["message"]
    if d["ok"] != eok or (eok and got != exp):
        bad += 1
        if bad < 12: print(q, "| ref", exp, "| got", got)
print(len(qs), "queries", bad, "bad")
sys.exit(1 if bad else 0)
