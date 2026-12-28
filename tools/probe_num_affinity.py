#!/usr/bin/env python3
"""Numeric text stored into INTEGER/NUMERIC/REAL/TEXT/untyped columns and
CAST to NUMERIC/INTEGER/REAL (integer literals that overflow, integral
reals past 2^51 and at -2^63, exponent forms), against sqlite3.

usage: python3 tools/probe_num_affinity.py [--bin B] [--seed S]"""
import sqlite3, subprocess, json, sys

from probe_options import options

OPT = options()
vals = ['1e15', '2251799813685247', '2251799813685248.0', '2251799813685247.0', '1e16', '4503599627370496.0', '-2251799813685248.0', '-2251799813685249.0', '1e17', '123456789012345678', '9.0e15', '-9223372036854775809', ' -9223372036854775809 ', '-9223372036854775808', '-9223372036854775808.0', '9223372036854775807', '9223372036854775808', '-9.223372036854775808e18', '0x10', '1e3', ' 12 ', '12abc', '1.5', '-0', '-0.0', '00012', '+5']
binp = OPT.bin
stmts = ["CREATE TABLE t (a INTEGER, b NUMERIC, c REAL, d TEXT, e);"]
qs = []
for v in vals:
    lit = "'" + v + "'"
    stmts.append(f"INSERT INTO t VALUES ({lit}, {lit}, {lit}, {lit}, {lit});")
    for ty in ['NUMERIC', 'INTEGER', 'REAL']:
        qs.append(f"SELECT CAST({lit} AS {ty}), typeof(CAST({lit} AS {ty}));")
    qs.append(f"SELECT {lit} + 0, typeof({lit} + 0);")
qs.append("SELECT a, typeof(a), b, typeof(b), c, typeof(c), d, typeof(d) FROM t;")
out = subprocess.run([binp, "--json"], input="\n".join(stmts + qs) + "\n", capture_output=True, text=True).stdout.splitlines()[len(stmts):]
c = sqlite3.connect(":memory:")
for s in stmts: c.execute(s.rstrip(';'))
bad = 0
for q, line in zip(qs, out):
    exp = [list(r) for r in c.execute(q.rstrip(';')).fetchall()]
    got = json.loads(line)["rows"]
    if exp != got:
        if len(exp) > 1:
            for e, g in zip(exp, got):
                if e != g and e[-2] not in ('-0.0', '-0'): bad += 1; print("row", e, g)  # (SQLite 3.45 stores 0 for them, 3.55 -0.0)
        else:
            bad += 1; print(q, exp, got)
print(bad, "bad")
sys.exit(1 if bad else 0)
