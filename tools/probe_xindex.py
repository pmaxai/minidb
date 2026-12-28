#!/usr/bin/env python3
"""Indexes on expressions and partial indexes (xindex.c) against sqlite3:
random UNIQUE / plain ones (expressions, COLLATE, WHERE) on a small table,
then INSERT [OR IGNORE | OR REPLACE], upserts without a target, UPDATE
[OR …] and DELETE, with the table compared after every change and errors
compared by message; the CREATE INDEX statements too (duplicates already
in the rows, refused expressions). Odd seeds use a database file and
reopen it halfway (the indexes are stored).

  tools/probe_xindex.py [--bin B] [--seed S] [--rounds N]
"""
import json, os, random, sqlite3, subprocess, sys, tempfile

from probe_options import options

OPT = options(20)

binp = OPT.bin
rounds = OPT.rounds
bad = total = 0
for seed in range(OPT.seed, OPT.seed + rounds):
    r = random.Random(seed)

    def val():
        k = r.random()
        if k < 0.12: return 'NULL'
        if k < 0.35: return f"'{r.choice(['a', 'A', 'b', 'B ', 'x', '1'])}'"
        if k < 0.45: return f"{r.randint(0, 3)}.0"
        return str(r.randint(0, 4))

    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b TEXT COLLATE NOCASE, c INTEGER, d)"]
    exprs = ["a", "b", "c", "lower(b)", "a + c", "b COLLATE BINARY", "coalesce(a, c)", "abs(c)", "d", "a || b",
             "substr(b, 1, 1)", "c * 2", "length(d)"]
    wheres = ["", " WHERE d IS NULL", " WHERE c > 1", " WHERE d = 0", " WHERE a IS NOT NULL AND c < 3",
              " WHERE b <> 'x'"]
    stmts = []
    for i in range(r.randint(1, 4)):
        items = ", ".join(r.sample(exprs, r.randint(1, 2)))
        uniq = r.random() < 0.7
        stmts.append(f"CREATE {'UNIQUE ' if uniq else ''}INDEX x{i} ON t ({items}){r.choice(wheres)}")
    for _ in range(60):
        k = r.random()
        cols = "(a, b, c, d)"
        row = f"({val()}, {val()}, {val()}, {r.choice(['NULL', '0', '1'])})"
        if k < 0.35:
            stmts.append(f"INSERT {r.choice(['', 'OR IGNORE ', 'OR REPLACE '])}INTO t {cols} VALUES {row}")
        elif k < 0.45:
            stmts.append(f"INSERT INTO t {cols} VALUES {row}, ({val()}, {val()}, {val()}, NULL)")
        elif k < 0.55:
            stmts.append(f"INSERT INTO t {cols} VALUES {row} ON CONFLICT DO NOTHING")
        elif k < 0.75:
            stmts.append(f"UPDATE {r.choice(['', 'OR IGNORE ', 'OR REPLACE '])}t SET {r.choice('abcd')} = {val()} "
                         f"WHERE id % {r.randint(2, 5)} = {r.randint(0, 1)}")
        elif k < 0.82:
            stmts.append(f"DELETE FROM t WHERE c = {r.randint(0, 4)}")
        elif k < 0.88:
            items = ", ".join(r.sample(exprs, r.randint(1, 2)))
            stmts.append(f"CREATE UNIQUE INDEX IF NOT EXISTS y{r.randint(0, 3)} ON t ({items}){r.choice(wheres)}")
        elif k < 0.92:
            stmts.append(f"DROP INDEX IF EXISTS {r.choice(['x0', 'x1', 'y0', 'y1'])}")
        else:
            stmts.append("SELECT name, sql FROM minidb_schema WHERE type = 'index' ORDER BY name")
            continue
        stmts.append("SELECT * FROM t ORDER BY id")
    path = None
    if seed % 2:
        fd, path = tempfile.mkstemp(suffix='.db')
        os.close(fd)
        os.unlink(path)
    half = len(stmts) // 2
    parts = [setup + stmts[:half], stmts[half:]] if path else [setup + stmts]
    out = []
    for part in parts:
        args = [binp, '--json'] + ([path] if path else [])
        out += subprocess.run(args, input=";\n".join(part) + ";\n", capture_output=True, text=True).stdout.strip().split("\n")
    if path:
        for f in (path, path + '-wal', path + '-journal'):
            if os.path.exists(f): os.unlink(f)
    db = sqlite3.connect(':memory:', isolation_level=None)
    for s in setup: db.execute(s)
    for q, o in zip(stmts, out[len(setup):]):
        total += 1
        sq = q.replace('minidb_schema', 'sqlite_schema')
        try: ref = ('ok', [list(x) for x in db.execute(sq).fetchall()])
        except Exception as e: ref = ('err', str(e))
        d = json.loads(o)
        got = ('ok', d.get('rows', [])) if d['ok'] else ('err', d['error']['message'])
        if got != ref:
            bad += 1
            if bad <= 6: print('BAD', seed, q, '\n   minidb', str(got)[:200], '\n   sqlite', str(ref)[:200])
print(total, 'statements', bad, 'differ')
sys.exit(1 if bad else 0)
