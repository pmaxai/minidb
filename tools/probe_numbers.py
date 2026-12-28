#!/usr/bin/env python3
"""Numeric literals at the edges (2^63, hex, 1e309, denormals, numeric
text) through + - * / % << >> & |, CAST, unary minus, comparisons and
abs(), in minidb and in sqlite3; prints the differing expressions.

usage: python3 tools/probe_numbers.py [--bin B] [--seed S]"""
import random, sqlite3, subprocess, json, sys, math

from probe_options import options

OPT = options(seed=5)
r = random.Random(OPT.seed)
lits = ["0", "-0", "1", "-1", "9223372036854775807", "-9223372036854775808", "9223372036854775808", "-9223372036854775809",
        "18446744073709551615", "0x7FFFFFFFFFFFFFFF", "0xFFFFFFFFFFFFFFFF", "0x8000000000000000", "1e308", "1e309", "-1e309", "1.7976931348623157e308",
        "4.9e-324", "1e-400", ".5", "5.", "1.5e3", "2.5", "-2.5", "0.1", "3", "7", "-7", "4611686018427387904", "3037000500", "-3037000500",
        "'12'", "'1e3'", "'0x10'", "' 4 '", "'-'", "''", "NULL", "'9223372036854775808'", "'-9223372036854775809'", "1e19", "-1e19", "9.2233720368547758e18"]
ops = ["+", "-", "*", "/", "%", "<<", ">>", "&", "|"]
exprs = []
for _ in range(4000):
    k = r.random()
    a, b = r.choice(lits), r.choice(lits)
    if k < 0.55: exprs.append(f"{a} {r.choice(ops)} {b}")
    elif k < 0.7: exprs.append(f"CAST({a} AS {r.choice(['INTEGER','REAL','TEXT','NUMERIC'])})")
    elif k < 0.8: exprs.append(f"-({a})" if a.startswith("-") else f"-{a}")
    elif k < 0.9: exprs.append(f"{a} {r.choice(['<','=','>','<=','!='])} {b}")
    else: exprs.append(f"abs({a})")
binp = OPT.bin
out = subprocess.run([binp, "--json"], input="".join(f"SELECT {e}, typeof({e});\n" for e in exprs), capture_output=True, text=True).stdout.splitlines()
c = sqlite3.connect(":memory:")
bad = 0
def norm(v):
    if isinstance(v, (int, float)) and not isinstance(v, bool) and abs(v) > 1.7976931348623157e308:
        return "inf" if v > 0 else "-inf"
    if isinstance(v, float):
        return "%.14e" % (v + 0.0)  # (-0.0 and 0.0 compare equal in the tests)
    return v
for e, line in zip(exprs, out):
    try: ref = [norm(x) for x in c.execute(f"SELECT {e}, typeof({e})").fetchone()]; rok = True
    except Exception as ex: ref, rok = str(ex), False
    d = json.loads(line)
    got = [norm(x) for x in d["rows"][0]] if d["ok"] else d["error"]["message"]
    if d["ok"] != rok or (rok and got != ref):
        bad += 1
        if bad < 15: print(e, "| ref", ref, "| got", got)
print(len(exprs), "exprs", bad, "bad")
sys.exit(1 if bad else 0)
