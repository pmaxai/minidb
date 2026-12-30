#!/usr/bin/env python3
"""Foreign keys where a change takes a parent's key that another row has: UPDATE OR REPLACE and
INSERT OR REPLACE delete that row, and what ON DELETE does to the rows that refer to it comes before
what ON UPDATE does (dml_change.c, fkey.c). Two parents, children of children, few rows or 5,000, in
memory or in a file that a new process opens; every table after every statement against sqlite3.

  tools/probe_fk_replace.py [--bin B] [--seed S] [--rounds N]"""
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

from probe_options import options

OPT = options(150)
ACTIONS = ["", "ON DELETE CASCADE", "ON DELETE SET NULL ON UPDATE CASCADE", "ON UPDATE CASCADE", "ON DELETE CASCADE ON UPDATE CASCADE", "ON UPDATE SET NULL", "ON DELETE SET NULL",
           "ON DELETE SET DEFAULT ON UPDATE CASCADE", "DEFERRABLE INITIALLY DEFERRED"]


def tables(r):
    key, n = r.choice(["id", "u"]), r.choice([12, 40, 5000])
    ids = sorted({1, *r.sample(range(1, 2 * n), n)})
    s = ["PRAGMA foreign_keys = ON", "CREATE TABLE d(id INTEGER PRIMARY KEY, u INT UNIQUE, n INT)",
         "CREATE TABLE e(id INTEGER PRIMARY KEY, did INT DEFAULT 1 REFERENCES d(%s) %s, n INT)" % (key, r.choice(ACTIONS)),
         "CREATE TABLE g(id INTEGER PRIMARY KEY, did INT REFERENCES d(%s) %s, eid INT REFERENCES e(id) %s)" % (key, r.choice(ACTIONS), r.choice(ACTIONS))]
    if r.random() < 0.4: s.append("CREATE INDEX ed ON e(did)")
    s.append("INSERT INTO d VALUES " + ", ".join("(%d, %d, %d)" % (i, i, i % 5) for i in ids))
    s.append("INSERT INTO e(did, n) VALUES " + ", ".join("(%d, %d)" % (r.choice(ids), r.randrange(9)) for _ in range(n)))
    s.append("INSERT INTO g(did, eid) VALUES " + ", ".join("(%d, %d)" % (r.choice(ids), r.randrange(1, n)) for _ in range(n // 2)))
    return key, ids, s


def change(r, key, ids):
    i = lambda: r.choice(ids)
    return r.choice(["UPDATE OR REPLACE d SET %s = %s + %d WHERE id IN (%d, %d, %d)" % (key, key, r.choice([1, 2, -1]), i(), i(), i()), "UPDATE OR REPLACE d SET %s = %d WHERE id = %d" % (key, i(), i()),
                     "UPDATE d SET %s = %s + 1 WHERE id = %d" % (key, key, i()), "DELETE FROM d WHERE id IN (%d, %d)" % (i(), i()), "INSERT OR REPLACE INTO d VALUES (%d, %d, 7)" % (i(), i()),
                     "UPDATE OR REPLACE d SET n = 3, %s = %s - 1 WHERE n = 2 AND id < 60" % (key, key), "INSERT INTO d VALUES (%d, %d, 8) ON CONFLICT DO UPDATE SET %s = %s + 1" % (i(), i(), key, key)])


def main():
    asked = bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        for n in range(OPT.rounds):
            r = random.Random(OPT.seed * 1000 + n)
            key, ids, load = tables(r)
            lite = sqlite3.connect(":memory:", isolation_level=None)
            for s in load: lite.execute(s)
            stmts = [s for _ in range(6) for s in (change(r, key, ids), "SELECT * FROM d ORDER BY id", "SELECT * FROM e ORDER BY id", "SELECT * FROM g ORDER BY id")]
            ask = lambda db, s: subprocess.run([OPT.bin, "--json"] + db, input=";\n".join(s) + ";\n", capture_output=True, text=True).stdout.splitlines()
            if r.random() < 0.5:
                db = [os.path.join(tmp, "%d.db" % n)]
                ask(db, load)
                out = ask(db, load[:1] + stmts)[1:]
            else:
                out = ask([], load + stmts)[len(load):]
            for i, s in enumerate(stmts):
                asked += 1
                got = json.loads(out[i]) if i < len(out) else {"ok": False, "error": "no answer"}
                try: want, err = [list(x) for x in lite.execute(s)], None
                except sqlite3.Error as e: want, err = None, str(e)
                if (want is None) == (not got["ok"]) and (not s.startswith("SELECT") or got.get("rows") == want): continue
                bad += 1
                if bad <= 5: print("seed %d round %d: %s\n  %s\n  %s\n  minidb %s\n  sqlite %s" % (OPT.seed, n, "; ".join(load[2:4]), "; ".join(x for x in stmts[:i] if x[0] != "S"), s, str(got)[:300], err or str([x for x in want if x not in got.get("rows", [])])[:300]))
                break
    print("%d statements, %d differ" % (asked, bad))
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
