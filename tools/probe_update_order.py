#!/usr/bin/env python3
"""In which order does an UPDATE meet the rows? Tables of 2 to 60 rows (with
a rowid or WITHOUT ROWID, some with a generated column) and random indexes
(plain, UNIQUE, DESC, several columns, on expressions, partial), against
Python's sqlite3. The order shows where rows count those changed before them
(`SET n = (SELECT count(*) FROM t WHERE m > 0), m = 1`), and where new values
meet old ones in a unique column: OR IGNORE and OR FAIL leave other rows, a
plain UPDATE fails or not; OR REPLACE changes a row again that took the key
of a later one. After each statement: whether it failed, and the
whole table. Exit 1 on a difference.

    tools/probe_update_order.py [--bin B] [--seed S] [--rounds N] [--steps N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def table(r):
    norowid = r.random() < 0.35
    kind = r.choice(["", "", " STORED", " VIRTUAL"])
    gen = r.choice(["b + 1", "a * 10 + b", "lower(c)", "-b"]) if kind else ""
    key = r.choice(["id INTEGER PRIMARY KEY", "id INT PRIMARY KEY"]) if not norowid else r.choice(["id INTEGER PRIMARY KEY", "id TEXT PRIMARY KEY", "id INT"])
    cols = [key, "a INT", r.choice(["b INT", "b INT", "b INT UNIQUE"]), "c TEXT", "n INT", "m INT DEFAULT 0"]
    if gen:
        cols.append("g AS (%s)%s%s" % (gen, kind, r.choice(["", "", " UNIQUE"])))
    if key == "id INT":
        cols.append(r.choice(["PRIMARY KEY (id, a)", "PRIMARY KEY (a, id)", "PRIMARY KEY (b, id DESC)"]))
    out = ["CREATE TABLE t (%s)%s" % (", ".join(cols), " WITHOUT ROWID" if norowid else "")]
    items = ["a", "b", "c", "a DESC", "b DESC", "n", "m", "c COLLATE NOCASE", "abs(b)", "a + b", "lower(c)", "b % 5"] + ["g"] * 3 * bool(gen)
    for i in range(r.choice([0, 1, 1, 2, 3])):
        its = r.sample(items, r.choice([1, 1, 2, 3]))
        out.append("CREATE %sINDEX i%d ON t (%s)%s" % (r.choice(["", "", "UNIQUE "]), i, ", ".join(its), r.choice(["", "", "", " WHERE a > 3", " WHERE b IS NOT NULL", " WHERE c > 'c'"])))
    n = r.choice([2, 7, 20, 60])
    for i in r.sample(range(1, n + 1), n):
        out.append("INSERT OR IGNORE INTO t (id, a, b, c) VALUES (%d, %d, %s, '%s')" % (i, r.randint(0, 9), r.choice(["NULL"] + [str(r.randint(-n, n))] * 9), r.choice("abcdeABC") + str(r.randint(0, 9))))
    if r.random() < 0.2:  # (of no rows: with statistics SQLite plans by them, minidb never does)
        out.insert(next(i for i, q in enumerate(out) if q.startswith("INSERT")), "ANALYZE")
    return out, gen


def step(r, gen):
    seen = "n = (SELECT count(*) FROM t x WHERE x.m > 0), m = 1"
    sets = [seen, seen, seen + ", b = b + 1", seen + ", a = a + 1", seen + ", c = c || 'x'", "b = b + 1", "b = b - 1", "b = -b", "b = a", "a = b, b = a", "b = id",
            "c = upper(c)", "a = a % 3", "b = b % 5", "c = 'c' || a", "b = (SELECT count(*) FROM t x WHERE x.m > 0) + coalesce(b, 0) - 3, m = 1", "id = id + 1", "id = -id",
            seen + ", id = id + 1", "id = CASE WHEN a > 2 THEN id + 1 ELSE id END", "id = id + (b IN (1, 2, 3, 5))", "id = id + 1, n = (SELECT count(*) FROM t x WHERE x.a > t.a), a = a + 1",
            "id = id + EXISTS (SELECT 1 FROM t x WHERE x.a = t.b)"] + ["a = a + 1, b = b + 1, n = (SELECT sum(x.g) FROM t x WHERE x.id <> t.id)", "b = (SELECT max(x.g) FROM t x) + coalesce(a, 0)"] * bool(gen)
    conds = ["a > 3", "a = 4", "b > 2", "b < 5", "b BETWEEN 1 AND 9", "c > 'c'", "c LIKE 'c%'", "a IN (1, 3, 5)", "b IS NOT NULL", "a > 3 AND b > 0", "a + b > 6", "lower(c) >= 'c'", "abs(b) < 6",
             "b % 5 = 1", "id > 4", "id % 2 = 0", "a = 4 OR b = 3", "c = 'c3' COLLATE NOCASE", "a > (SELECT min(a) FROM t)", "b % 5 IN (1, 2)"] + ["g > 1", "g IS NOT NULL", "g < 8 AND a > 3"] * bool(gen)
    where = " WHERE " + " AND ".join(r.sample(conds, r.choice([1, 1, 1, 2]))) if r.random() < 0.7 else ""
    if r.random() < 0.08:
        return "DELETE FROM t" + where
    return "UPDATE%s t SET %s%s" % (r.choice(["", "", "", " OR IGNORE", " OR IGNORE", " OR FAIL", " OR REPLACE"]), r.choice(sets), where)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=300)
    ap.add_argument("--steps", type=int, default=6)
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        start, gen = table(r)
        good = []
        for q in start:
            try:
                lite.execute(q)
                good.append(q)
            except sqlite3.Error:  # (an index that is not possible)
                pass
        look = "SELECT * FROM t ORDER BY id, a, b"
        qs = []
        for _ in range(a.steps):
            qs += [step(r, gen), look]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(good + qs) + ";\n", capture_output=True, text=True)
        lines = out.stdout.splitlines()[len(good):]
        for i, q in enumerate(qs):
            try:
                want = [list(x) for x in lite.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            got = json.loads(lines[i]) if i < len(lines) else {"ok": None, "error": {"message": "no answer " + out.stderr[-300:]}}
            total += i % 2 == 0
            same = got["ok"] is False if isinstance(want, str) else got["ok"] if i % 2 == 0 else got.get("rows") == want
            if same:
                continue
            differ += 1
            if differ <= a.show:
                print("seed %d:\n  %s;" % (seed, ";\n  ".join(good + qs[:i + 1])))
                print("  sqlite %s\n  minidb %s" % (str(want)[:600], str(got.get("rows", got))[:600]))
            break
    print("%d statements, %d differ" % (total, differ))
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
