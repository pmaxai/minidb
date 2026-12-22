#!/usr/bin/env python3
"""The kept unique-key lookups (keyidx.c) against Python's sqlite3: tables
of 60 to 3000 rows with PRIMARY KEY, UNIQUE keys of one and two columns
(NOCASE, NULLs) and unique indexes on expressions, changed by INSERT (at
the end, in the middle, many rows, OR IGNORE / REPLACE, upserts), UPDATE
(of keys, of others, of rowids), DELETE, transactions and savepoints that
are rolled back; error or not, changes() and the row a key finds after
every statement, the whole table now and then. Every third seed works on
a file that is opened again and again. Exit 1 on a difference.

usage: tools/probe_keyidx.py [SEED] [BIN] [ROUNDS]"""
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def script(r):
    n = r.choice([60, 70, 200, 1000, 3000])
    ids = n * r.choice([1, 2, 5])
    tab = r.choice(["id INTEGER PRIMARY KEY, a INT UNIQUE, b TEXT, c INT, UNIQUE (b, c)",
                    "id INTEGER PRIMARY KEY, a INT, b TEXT COLLATE NOCASE UNIQUE, c INT",
                    "id INT PRIMARY KEY, a INT, b TEXT UNIQUE, c INT",
                    "id INTEGER PRIMARY KEY, a INT, b TEXT, c INT UNIQUE ON CONFLICT REPLACE",
                    "id INTEGER PRIMARY KEY AUTOINCREMENT, a INT UNIQUE, b TEXT, c INT"])
    out = ["CREATE TABLE t (%s);" % tab]
    # an UPDATE to a rowid above all others moves minidb's counter, not
    # SQLite's; a failed OR FAIL does not save SQLite's (a rowid is used twice)
    auto = "AUTOINC" in tab
    if r.random() < 0.3:
        out.append("CREATE UNIQUE INDEX x ON t (%s);" % r.choice(["a, b", "abs(a), c", "c) WHERE (c > 500", "b, a"]))
    if r.random() < 0.5:
        out.append("CREATE INDEX y ON t (%s);" % r.choice("abc"))

    def word():
        w = "k%d" % r.randint(0, ids)
        return "NULL" if r.random() < 0.03 else "'%s'" % (w.upper() if r.random() < 0.2 else w)

    def num():
        return "NULL" if r.random() < 0.03 else str(r.randint(0, ids))

    def row(i=None):
        return "(%s, %s, %s, %s)" % (i if i is not None else r.choice([num(), "NULL", num()]), num(), word(), num())

    out.append("INSERT OR IGNORE INTO t VALUES %s;" % ", ".join(row(i * ids // n + 1) for i in range(n)))
    level = 0
    for _ in range(60):
        k = r.random()
        mode = r.choice(["", "", "", "OR IGNORE ", "OR REPLACE ", "OR REPLACE ", "" if auto else "OR FAIL "])
        some = r.choice(["id = %d" % r.randint(0, ids), "a = %d" % r.randint(0, ids), "b = %s" % word(), "c = %d" % r.randint(0, ids),
                         "id BETWEEN %d AND %d" % (lambda x: (x, x + r.choice([3, 40, 400])))(r.randint(0, ids)),
                         "id %% %d = 0" % r.choice([2, 7, 50])])
        if k < 0.35:
            up = ""
            if r.random() < 0.35:
                up = " ON CONFLICT %sDO %s" % (r.choice(["", "(id) "]), r.choice(["NOTHING", "UPDATE SET a = excluded.a", "UPDATE SET b = excluded.b, c = c + 1"]))
                up = up.replace("CONFLICT DO UPDATE", "CONFLICT (id) DO UPDATE")
            out.append("INSERT %sINTO t VALUES %s%s;" % (mode, ", ".join(row() for _ in range(r.choice([1, 1, 1, 2, 5, 20, 100]))), up))
        elif k < 0.7:
            what = r.choice(["a = %s" % num(), "a = a + 1", "b = %s" % word(), "b = b || 'x'", "c = c + 1", "c = c", "a = -a, c = id",
                             "id = id + %d" % r.choice([1, -1, ids]) if not auto else "id = id - 1",
                             "id = %d" % r.randint(0, 2 * ids if not auto else ids // 2), "b = upper(b)"])
            out.append("UPDATE %st SET %s WHERE %s;" % (mode, what, some))
        elif k < 0.82:
            out.append("DELETE FROM t WHERE %s;" % some)
        elif level == 0:
            out.append("BEGIN;")
            level = 1
        else:
            s = r.choice(["COMMIT;", "ROLLBACK;", "SAVEPOINT s;", "ROLLBACK TO s;", "RELEASE s;"])
            if s in ("COMMIT;", "ROLLBACK;"):
                level = 0
            out.append(s)
        out.append("SELECT changes(), (SELECT count(*) FROM t), (SELECT min(id) FROM t WHERE b = %s), (SELECT min(c) FROM t WHERE a = %d), "
                   "(SELECT max(id) FROM t);" % (word(), r.randint(0, ids)))
        if r.random() < 0.15:
            out.append("SELECT rowid, * FROM t;")
    out.append("SELECT rowid, * FROM t;")
    return out


def split(stmts, r):
    """Parts that begin with a change outside a transaction."""
    parts, level = [[]], 0
    for s in stmts:
        if level == 0 and s.startswith(("INSERT", "UPDATE", "DELETE")) and r.random() < 0.3:
            parts.append([])
        level = 1 if s == "BEGIN;" else 0 if s in ("COMMIT;", "ROLLBACK;") else level
        parts[-1].append(s)
    return parts


def main():
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    binary = sys.argv[2] if len(sys.argv) > 2 else "./minidb"
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 60
    bad = total = 0
    for sd in range(seed, seed + rounds):
        stmts = script(random.Random(sd))
        parts, args = [stmts], []
        if sd % 3 == 0:  # a file, opened again every few changes
            args = [os.path.join(tempfile.mkdtemp(), "t.db")]
            parts = split(stmts, random.Random(sd))
        lines = []
        for part in parts:
            p = subprocess.run([binary, "--json"] + args, input="\n".join(part) + "\n", capture_output=True, text=True, check=False)
            if p.returncode:
                print("seed", sd, p.stderr[-1500:])
                bad += 1
            lines += p.stdout.splitlines()
        db = sqlite3.connect(":memory:", isolation_level=None)
        for i, (s, o) in enumerate(zip(stmts, lines)):
            total += 1
            g = json.loads(o)
            try:
                want, ok = [list(x) for x in db.execute(s.rstrip(";"))], True
            except sqlite3.Error as e:
                want, ok = str(e), False
            if ok != g["ok"] or (ok and "rows" in g and want != g["rows"]):
                bad += 1
                if bad <= 3:
                    last = [x for x in stmts[:i] if not x.startswith("SELECT")][-3:]
                    d = [(x, y) for x, y in zip(want, g.get("rows", [])) if x != y][:3] if ok else want
                    print("DIFF seed %d statement %d: %s\n  %s\n  after: %s\n  %s\n  %s" %
                          (sd, i, stmts[0], s[:300], "\n         ".join(x[:300] for x in last), str(d)[:400], o[:300]))
                break
    print("statements", total, "bad", bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
