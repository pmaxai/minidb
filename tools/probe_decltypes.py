#!/usr/bin/env python3
"""Column affinity from declared types (SQLite rules: INT, CHAR/CLOB/TEXT,
BLOB or none, REAL/FLOA/DOUB, else NUMERIC; "FLOATING POINT" is INTEGER)
with text, numbers, blobs stored into each, against sqlite3.
usage: python3 tools/probe_decltypes.py [--bin B] [--seed S]"""
import sqlite3, subprocess, json, sys

from probe_options import options

OPT = options()
types = ["INT", "INTEGER", "TINYINT", "BIGINT", "UNSIGNED BIG INT", "INT2", "CHARACTER(20)", "VARCHAR(255)", "NCHAR(55)", "NATIVE CHARACTER(70)", "TEXT", "CLOB", "BLOB", "", "REAL", "DOUBLE", "DOUBLE PRECISION", "FLOAT", "NUMERIC", "DECIMAL(10,5)", "BOOLEAN", "DATE", "DATETIME", "STRING", "FLOATING POINT", "POINT", "INTERNATIONAL", "CHARINT", "BLOBY", "TEXTINT", "XYZ", "ANY"]
vals = ["'12'", "'12.0'", "'1.5'", "'abc'", "12", "12.0", "1.5", "X'31'", "NULL", "' 7 '", "'1e2'", "'0x10'"]
binp = OPT.bin
stmts = []
for i, t in enumerate(types):
    stmts.append(f"CREATE TABLE t{i} (v {t});")
    for v in vals: stmts.append(f"INSERT INTO t{i} VALUES ({v});")
qs = [f"SELECT v, typeof(v) FROM t{i} ORDER BY rowid;" for i in range(len(types))]
out = subprocess.run([binp, "--json"], input="\n".join(stmts + qs) + "\n", capture_output=True, text=True).stdout.splitlines()[len(stmts):]
c = sqlite3.connect(":memory:")
for s in stmts: c.execute(s.rstrip(';'))
bad = 0
for t, q, line in zip(types, qs, out):
    exp = [[{"blob": x.hex()} if isinstance(x, bytes) else x for x in r] for r in c.execute(q.rstrip(';')).fetchall()]
    got = json.loads(line)["rows"]
    if exp != got:
        bad += 1; print(repr(t), exp, got)
print(len(qs), "types", bad, "bad")
sys.exit(1 if bad else 0)
