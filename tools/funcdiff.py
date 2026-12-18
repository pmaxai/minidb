#!/usr/bin/env python3
"""Function difftest: random scalar function calls, LIKE/GLOB, CAST and
operators on literal arguments, run in minidb and in Python's sqlite3
(SPEC hard rule 2); prints the differing ones.

  python3 tools/funcdiff.py [SEED] [BIN]
"""
import json
import math
import os
import random
import sqlite3
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = sys.argv[2] if len(sys.argv) > 2 else os.path.join(REPO, "minidb")
c = sqlite3.connect(':memory:')
rnd = random.Random(int(sys.argv[1]) if len(sys.argv) > 1 else 1)
LITS = ["NULL", "0", "1", "-1", "2", "3", "-3", "7", "0.5", "-2.5", "1e20", "'abc'", "'ABC'", "''", "' a b '", "'xyx'", "'x'", "'straße'", "'ÄÖü'", "'日本語'", "X'4142'", "X''", "'12'", "'3.5e1'", "'-0'", "'%'", "'_b%'", "'a_c'", "9223372036854775807", "-9223372036854775808"]
FUNCS = {"substr": (2, 3), "instr": (2, 2), "trim": (1, 2), "ltrim": (1, 2), "rtrim": (1, 2), "replace": (3, 3), "hex": (1, 1), "length": (1, 1), "upper": (1, 1), "lower": (1, 1), "abs": (1, 1), "typeof": (1, 1), "quote": (1, 1), "coalesce": (2, 4), "ifnull": (2, 2), "nullif": (2, 2), "iif": (3, 3), "max": (2, 3), "min": (2, 3), "round": (1, 2)}
exprs = []
for _ in range(4000):
    k = rnd.random()
    if k < 0.75:
        f = rnd.choice(list(FUNCS))
        lo, hi = FUNCS[f]
        exprs.append(f"{f}({', '.join(rnd.choice(LITS) for _ in range(rnd.randint(lo, hi)))})")
    elif k < 0.85:
        exprs.append(f"{rnd.choice(LITS)} {rnd.choice(['LIKE', 'NOT LIKE', 'GLOB'])} {rnd.choice(LITS)}")
    elif k < 0.92:
        exprs.append(f"CAST({rnd.choice(LITS)} AS {rnd.choice(['INTEGER', 'REAL', 'TEXT', 'NUMERIC', 'BLOB'])})")
    else:
        exprs.append(f"{rnd.choice(LITS)} {rnd.choice(['+', '-', '*', '/', '%', '||', '<', '=', 'IS', '>='])} {rnd.choice(LITS)}")
inp = "".join(f"SELECT {e};\n" for e in exprs)
out = subprocess.run([BIN, "--json"], input=inp, capture_output=True, text=True).stdout.splitlines()
bad = 0
def norm(v):
    if isinstance(v, bytes): return {"blob": v.hex()}
    if isinstance(v, float) and not math.isnan(v): return float(f"{v:.9g}")
    return v
for e, line in zip(exprs, out):
    m = json.loads(line)
    try:
        ref = norm(c.execute("SELECT " + e).fetchone()[0]); rok = True
    except Exception as ex:
        ref, rok = str(ex), False
    if m["ok"] != rok or (rok and norm(m["rows"][0][0]) != ref):
        bad += 1
        if bad < 12: print(e, "| mine", line[-80:], "| ref", ref)
print(len(exprs), "calls,", bad, "differences")
sys.exit(1 if bad else 0)
