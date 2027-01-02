#!/usr/bin/env python3
"""UPDATEs that move rows to other keys while later ones are still to come,
against Python's sqlite3: SET id = id + 1, by a CASE, a subquery or values of
a joined table (UPDATE … FROM), OR REPLACE, IGNORE, FAIL or neither, on tables
with a rowid and WITHOUT ROWID, some with a trigger that notes each change.
SQLite takes the rows one after another by their keys: a row that OR REPLACE
moves onto a later one's key is changed again at that one's turn. After each
statement: whether it failed, the whole table, and what the trigger noted.
Exit 1 on a difference.

    tools/probe_update_moves.py [--bin B] [--seed S] [--rounds N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOOK = ("SELECT (SELECT group_concat(id || ':' || coalesce(a, '-') || ':' || coalesce(b, '-') || c, ' ') FROM (SELECT * FROM t ORDER BY id)), "
        "(SELECT group_concat(o || '>' || n || ':' || coalesce(x, '-'), ' ') FROM log)")


def script(r):
    norowid = r.random() < 0.35
    key = r.choice(["INTEGER PRIMARY KEY", "INT PRIMARY KEY"])
    out = ["CREATE TABLE t(id %s, a INT, b INT%s, c TEXT)%s" % (key, r.choice(["", " UNIQUE"]), " WITHOUT ROWID" if norowid else ""),
           "CREATE TABLE u(k INT, d INT, e INT)", "CREATE TABLE log(o, n, x)"]
    if r.random() < 0.4:
        out.append("CREATE INDEX i0 ON t(%s)" % r.choice(["a", "b", "c, a", "a DESC", "a % 3", "b) WHERE (a > 1"]))
    n = r.choice([3, 8, 20])
    for i in r.sample(range(1, n + 1), n - r.randrange(2)):
        out.append("INSERT OR IGNORE INTO t VALUES (%d, %d, %s, 'c%d')" % (i, r.randrange(6), r.choice(["NULL"] + [str(r.randrange(30))] * 5), r.randrange(4)))
    for i in range(r.choice([2, 6])):
        out.append("INSERT INTO u VALUES (%d, %d, %d)" % (r.randrange(6) if r.random() < 0.5 else i, r.randrange(4), r.randrange(30)))
    if r.random() < 0.4:
        out.append("CREATE TRIGGER g AFTER UPDATE ON t BEGIN INSERT INTO log VALUES (old.id, new.id, new.a); END")
    qs = []
    for _ in range(3):
        how = r.choice(["", " OR IGNORE", " OR REPLACE", " OR REPLACE", " OR FAIL"])
        if r.random() < 0.5:
            sets = r.choice(["id = id + 1", "id = id + u.d", "b = b + 1", "b = u.e", "a = u.d, b = b + u.d", "id = id + 1, a = u.e", "c = c || u.e, id = id - u.d"])
            tail = " FROM u WHERE " + r.choice(["u.k = t.a", "u.k = t.id", "u.k = t.a AND u.d > 0"])
        else:
            sets = r.choice(["id = id + 1", "id = id + (SELECT coalesce(max(d), 0) FROM u WHERE u.k = t.a)", "b = b + 1", "b = id", "a = b % 5, b = b + 1", "id = CASE WHEN a > 2 THEN id + 1 ELSE id END, a = a + 1",
                             "id = id + (SELECT count(*) FROM t x WHERE x.a > t.a)", "id = id - 1, c = c || (SELECT group_concat(x.c, '') FROM t x WHERE x.a = t.a AND x.id < t.id)", "id = id + (b BETWEEN 3 AND 9)", "id = -id"])
            tail = r.choice([" WHERE a > 1", "", " WHERE id > 2", " WHERE b IS NOT NULL"])
        qs += ["UPDATE%s t SET %s%s" % (how, sets, tail), LOOK]
    return out, qs


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=400)
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        start, qs = script(random.Random(seed))
        lite = sqlite3.connect(":memory:", isolation_level=None)
        for q in start:
            lite.execute(q)
        run = subprocess.run([a.bin, "--json"], input=";\n".join(start + qs) + ";\n", capture_output=True, text=True)
        lines = run.stdout.splitlines()[len(start):]
        for i, q in enumerate(qs):
            try:
                want = [list(x) for x in lite.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            got = json.loads(lines[i]) if i < len(lines) else {"ok": None, "error": {"message": "no answer " + run.stderr[-300:]}}
            total += i % 2 == 0
            if got["ok"] is False if isinstance(want, str) else got["ok"] if i % 2 == 0 else got.get("rows") == want:
                continue
            differ += 1
            if differ <= a.show:
                print("seed %d:\n  %s;\n  sqlite %s\n  minidb %s" % (seed, ";\n  ".join(start + qs[:i + 1]), str(want)[:600], str(got.get("rows", got))[:600]))
            break
    print("%d statements, %d differ" % (total, differ))
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
