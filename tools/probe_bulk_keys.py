#!/usr/bin/env python3
"""Statements that write hundreds of rows at once, against sqlite3: which
rows meet a unique key of the table or of each other (constraint.c,
newkeys.c, keyidx.c).

Tables with unique keys on plain, NOCASE, several and generated columns
(also computed from the rowid), on the rowid with another column, on
expressions and partial; NOT NULL with a DEFAULT that takes a NULL's place,
keys with ON CONFLICT actions of their own, WITHOUT ROWID, AUTOINCREMENT.
INSERT [OR IGNORE | REPLACE | …] … SELECT of 20 to 900 rows in several
orders, upserts, UPDATE [OR …] of many rows, DELETE; after each the rows, changes() and
integrity_check.

    python3 tools/probe_bulk_keys.py [--bin ./minidb] [--seed 1] [--rounds 40] [--steps 12] [--file]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ORS = ["", "", " OR IGNORE", " OR IGNORE", " OR REPLACE", " OR REPLACE", " OR ABORT", " OR FAIL"]


def table(r):
    cols, more, writes = [], [], ["a", "b", "c"]
    late = r.random() < 0.4
    if late:
        cols.append("id INTEGER PRIMARY KEY%s" % r.choice(["", "", " AUTOINCREMENT"]))
        if r.random() < 0.5:
            writes.append("id")
    act = lambda: r.choice(["", "", "", " ON CONFLICT IGNORE", " ON CONFLICT REPLACE"])
    cols.append("a INT%s" % r.choice(["", "", " UNIQUE" + act(), " NOT NULL ON CONFLICT REPLACE DEFAULT 7", " NOT NULL ON CONFLICT IGNORE"]))
    cols.append("b TEXT%s%s" % (r.choice(["", " COLLATE NOCASE"]), r.choice(["", "", " NOT NULL DEFAULT 'none'", " UNIQUE" + act()])))
    cols.append("c")
    if r.random() < 0.5:
        g = r.choice(["a %% %d", "a + length(b)", "lower(b)"] + (["id %% %d", "id %% %d + a"] if late else []))
        cols.append("g AS (%s) STORED%s" % (g % r.randint(20, 300) if "%d" in g else g, r.choice([" UNIQUE" + act(), ""])))
    names = [x.split()[0] for x in cols]
    if r.random() < 0.6:
        more.append("UNIQUE (%s)%s" % (", ".join(r.sample([n for n in names], 2)), act()))
    if not late and r.random() < 0.3:
        more.append("PRIMARY KEY (%s)%s" % (", ".join(r.sample(["a", "b", "c"], r.choice([1, 2]))), act()))
    norowid = more and more[-1].startswith("PRIMARY") and r.random() < 0.6
    out = ["CREATE TABLE t (%s)%s" % (", ".join(cols + more), " WITHOUT ROWID" if norowid else "")]
    if r.random() < 0.3:
        out.append("CREATE UNIQUE INDEX x ON t (%s)%s" % (r.choice(["a", "b", "a, c", "abs(a)", "b, a"]), r.choice(["", "", " WHERE a > 100"])))
    return out, writes, names, late


def value(r, col, m):
    if col in ("a", "id"):
        return r.choice(["i %% %d" % m, "i * 7919 %% %d" % m, "iif(i %% 9 = 0, NULL, i %% %d)" % m, "i + 500", "%d - i" % m])
    if col == "b":
        return r.choice(["'k' || (i %% %d)" % m, "iif(i %% 2, 'K', 'k') || (i * 31 %% %d)" % m, "iif(i %% 11 = 0, NULL, 'long text in front ' || (i %% %d))" % m, "i %% %d" % m])
    return r.choice(["i %% %d" % r.randint(1, m), "NULL", "i / 2.0", "'c'"])


def step(r, writes, names, norowid, acts):
    n, m = r.choice([20, 60, 200, 400, 900]), r.choice([5, 50, 150, 400, 2000])
    k = r.random()
    if k < 0.65:
        cols = [c for c in writes if r.random() < 0.85] or ["a"]
        order = r.choice(["", " ORDER BY i DESC", " ORDER BY i * 37 % 101, i", " ORDER BY 1, i"])
        up = "" if r.random() < 0.85 or order == " ORDER BY 1, i" else " ON CONFLICT DO NOTHING"
        q = "INSERT%s INTO t (%s) SELECT %s FROM n WHERE i <= %d%s%s" % (r.choice(ORS), ", ".join(cols), ", ".join(value(r, c, m) for c in cols), n, order, up)
        return q
    if k < 0.9 and not (norowid and acts):  # (which rows an UPDATE OR … of a table WITHOUT ROWID meets first: sqlite3 may walk another key)
        c = r.choice([x for x in writes if x != "id"])
        to = {"a": ["a + 1", "a %% %d" % m, "-a", "c"], "b": ["b || 'x'", "upper(b)", "a"], "c": ["a", "c + 1", "NULL"]}[c]
        return "UPDATE%s t SET %s = %s%s" % ("" if norowid else r.choice([x for x in ORS if x != " OR FAIL"]), c, r.choice(to), r.choice(["", " WHERE a % 3 > 0", " WHERE a < %d" % m]))
    return "DELETE FROM t WHERE %s" % r.choice(["a % 2 = 0", "a > %d" % m, "b LIKE 'k1%'", "1"])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=40)
    ap.add_argument("--steps", type=int, default=12)
    ap.add_argument("--file", action="store_true")
    a = ap.parse_args()
    total = wrong = failed = skipped = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        make, writes, names, late = table(r)
        start = ["CREATE TABLE n (i INTEGER PRIMARY KEY)", "INSERT INTO n WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 900) SELECT i FROM c"] + make
        try:
            for s in start:
                lite.execute(s)
        except sqlite3.Error:
            skipped += 1
            continue
        look = "SELECT %s FROM t ORDER BY %s" % (", ".join(names), ", ".join(str(i + 1) for i in range(len(names))))
        qs = []
        for _ in range(a.steps):
            qs += [step(r, writes, names, "WITHOUT" in make[0], "ON CONFLICT" in "".join(make)), "SELECT changes()", look, "PRAGMA integrity_check"]
        with tempfile.TemporaryDirectory() as d:
            out = subprocess.run([a.bin, "--json"] + ([os.path.join(d, "x.db")] if a.file else []), input=";\n".join(start + qs) + ";\n", capture_output=True, text=True)
        lines = out.stdout.splitlines()[len(start):]
        before = ""
        for i, q in enumerate(qs):
            total += 1
            got = json.loads(lines[i]) if i < len(lines) else {"ok": False, "error": {"message": "no answer " + out.stderr[-300:]}}
            try:
                want = [list(x) for x in lite.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            if isinstance(want, str):
                failed += 1
                same = not got["ok"] and "no answer" not in got["error"]["message"]
                if "OR FAIL" in q:
                    break  # (which rows were written before is a matter of the way they are read)
            elif i % 4 == 0:
                same = got["ok"]
            else:
                same = got.get("rows") == want
            if not same:
                wrong += 1
                g, w = got.get("rows"), want
                at = next((j for j, (x, y) in enumerate(zip(g or [], w)) if x != y), -1) if isinstance(w, list) else -1
                print("WRONG seed %d: %s\n  %s\n  behind: %s\n  %d: sqlite %s\n     minidb %s" % (seed, make, q, before, at, str(w[at] if isinstance(w, list) and w else w)[:200], str(g[at] if g else got)[:200]))
                break
            if i % 4 == 0:
                before = q
    print("%d statements, %d fail in both, %d wrong (%d tables not possible)" % (total, failed, wrong, skipped))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
