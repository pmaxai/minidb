#!/usr/bin/env python3
"""INSERT … ON CONFLICT of several rows (upsert_bulk.c works them out
together) against sqlite3: rows that meet rows of the table, each other, or
the same one again and again; keys of one and two columns, NOCASE, NULLs in
keys, the rowid, no target; tables with further unique keys, CHECK, NOT
NULL, defaults, generated columns, AUTOINCREMENT, without INTEGER PRIMARY
KEY; values of other types than the columns; WHERE on the DO UPDATE; errors
in the middle. The table, changes() and last_insert_rowid() are compared
after every statement. (SQLite 3.55 shows excluded.* with the columns' types
also after a conflict on the rowid; run it with an older one,
docs/DEVELOPMENT.md "Which SQLite".)

  tools/probe_upsert.py [--bin ./minidb] [--seed N] [--rounds N] [--steps N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

import two_sqlites

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def value(r, kind, wide):
    k = r.random()
    if kind == "text":
        if k < 0.05:
            return "NULL"
        if k < 0.1:
            return str(r.randint(0, 9))
        s = f"key number {r.randint(0, wide)}"
        return f"'{s.upper() if r.random() < 0.1 else s}'"
    if k < 0.07:
        return "NULL"
    if k < 0.12:
        return f"'{r.randint(0, wide)}'"
    if k < 0.17:
        return f"{r.randint(0, wide)}.0"
    if k < 0.19:
        return "'abc'"
    if k < 0.24:
        return str(-r.randint(1, 5))
    return str(r.randint(0, wide))


def first_other(want, out):
    for i, (w, got) in enumerate(zip(want, out)):
        g = json.loads(got)
        if isinstance(w, str):
            m = g.get("error", {}).get("message", "")
            if g["ok"] or (m != w and "constraint failed" in w): return i
        elif not g["ok"] or ("rows" in g and g["rows"] != w):
            return i
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--steps", type=int, default=30)
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--plain", action="store_true", help="without what is a connection's own: changes() (for tools/procs_shell.py)")
    a = ap.parse_args()
    bad = total = fails = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        wide = r.choice([5, 20, 200])
        idc = r.choice(["id INTEGER PRIMARY KEY", "id INTEGER PRIMARY KEY", "id INTEGER PRIMARY KEY AUTOINCREMENT", "id INT"])
        k1 = r.choice(["k TEXT UNIQUE", "k TEXT UNIQUE", "k TEXT COLLATE NOCASE UNIQUE", "k TEXT", "k TEXT NOT NULL UNIQUE"])
        extra = r.choice(["", ", UNIQUE (a, b)", ", UNIQUE (b)", ", CHECK (n < 30)", ", CHECK (a IS NULL OR a <> 3)"])
        gen = r.choice(["", ", g AS (k || ':' || n) STORED", ", g AS (n * 2)", ", g AS (id + 1), h AS (g || 'x')"])
        n = r.choice(["n INT DEFAULT 0", "n INT", "n INT NOT NULL DEFAULT 7", "n REAL"])
        sts = [f"CREATE TABLE t ({idc}, {k1}, a INT, b, {n}{gen}{extra})"]
        if "UNIQUE" not in k1:
            sts.append(r.choice(["CREATE UNIQUE INDEX t_ka ON t (k, a)", "CREATE UNIQUE INDEX t_k ON t (k)"]))
        if r.random() < 0.3:
            sts.append(r.choice(["CREATE INDEX t_n ON t (n)", "CREATE INDEX t_a ON t (a, n)", "CREATE UNIQUE INDEX t_n1 ON t (n + 1)"]))
        sts += ["CREATE TABLE w (x INTEGER PRIMARY KEY, y INT, z TEXT)", "INSERT INTO w VALUES " + ", ".join(f"({x}, {r.randint(0, 5)}, 'k{r.randint(0, 9)}')" for x in range(1, 13)), "CREATE VIEW vt AS SELECT count(*) AS c, sum(n) AS s FROM t"]
        two = any("(k, a)" in s for s in sts)
        key = "(k, a)" if two else "(k)"
        for _ in range(a.steps):
            cols = r.choice([["k", "a", "n"], ["k", "n"], ["k", "a", "b", "n"], ["id", "k", "a", "n"], ["id", "k", "n"], ["id", "a"], ["n", "k"], ["rowid", "k", "n"]])
            rows = r.choice([2, 2, 3, 5, 10, 40])
            kinds = {"k": "text"}
            vals = ", ".join("(" + ", ".join(value(r, kinds.get(c, "int"), 25 if c == "n" else wide) for c in cols) + ")" for _ in range(rows))
            tgt = r.choice([key, key, key, "(id)" if "PRIMARY" in idc else key, ""])
            acts = ["n = excluded.n", "n = n + excluded.n", "n = t.n + 1, b = excluded.a", "b = excluded.n || 'b'", "a = excluded.a" if not two else "b = 1",
                    "b = excluded.id", "b = excluded.b, n = 5", "n = 'x'", "n = NULL", "k = excluded.k || '+'", "b = b || k", "n = coalesce(excluded.n, 0) + coalesce(n, 0)",
                    "n = (SELECT count(*) FROM t)", "b = random() * 0", "a = 3", "n = n + 20", "b = excluded.rowid", "b = rowid",
                    "n = (SELECT count(*) FROM w WHERE y = excluded.n)", "b = coalesce((SELECT max(z) FROM w WHERE x < t.n), b), n = n + 1", "n = (SELECT c FROM vt)", "n = n + (SELECT s % 7 FROM vt)",
                    "n = (SELECT y FROM w WHERE x = t.rowid) + (SELECT count(*) FROM t)", "b = (WITH q AS (SELECT y FROM w WHERE x > excluded.n) SELECT sum(y) FROM q)"]
            act = "NOTHING" if not tgt or r.random() < 0.2 else "UPDATE SET " + r.choice(acts) + r.choice(["", "", "", " WHERE excluded.n > n", " WHERE n < 10", " WHERE t.id % 2", " WHERE EXISTS (SELECT 1 FROM w WHERE y = excluded.n AND x > 3)", " WHERE (SELECT count(*) FROM t) > 3"])
            src = f"VALUES {vals}" if r.random() < 0.7 else f"SELECT {', '.join(cols)} FROM (SELECT {', '.join('column%d AS %s' % (i + 1, c) for i, c in enumerate(cols))} FROM (VALUES {vals})) WHERE true"
            sts.append(f"INSERT INTO t ({', '.join(cols)}) {src} ON CONFLICT {tgt} DO {act}")
            sts.append("SELECT rowid, * FROM t ORDER BY rowid")
            if not a.plain:
                sts.append("SELECT changes(), last_insert_rowid()")
            if r.random() < 0.15:
                sts.append(r.choice([f"DELETE FROM t WHERE rowid % 3 = {r.randint(0, 2)}", "UPDATE t SET n = 1", f"DELETE FROM t WHERE rowid > {r.randint(1, wide)}",
                                     "BEGIN", "COMMIT", "ROLLBACK"]))
        db = sqlite3.connect(":memory:", isolation_level=None)
        want = []
        for st in sts:
            try:
                want.append([list(z) for z in db.execute(st).fetchall()])
            except sqlite3.Error as e:
                want.append(str(e))
        with tempfile.TemporaryDirectory() as d:
            p = subprocess.run([a.bin, "--json"] + ([os.path.join(d, "t.db")] if a.file else []), input=";\n".join(sts) + ";\n", capture_output=True, text=True, errors="replace")
        out = p.stdout.strip().split("\n")
        if p.returncode or len(out) != len(sts):
            print(f"seed {seed}: exit {p.returncode}, {len(out)} answers for {len(sts)}: {sts[len(out)] if len(out) < len(sts) else ''}\n{p.stderr[:1500]}")
            bad += 1
            continue
        total += len(sts)
        fails += sum(isinstance(w, str) for w in want)
        i = first_other(want, out)
        if i is not None:  # (the older version's: excluded.a has the type of the value written, not of its column)
            old = two_sqlites.older(sts)
            if old: i = first_other([w[7:] if isinstance(w, str) else w for w in old], out)
        if i is not None:
            bad += 1
            before = next((s for s in reversed(sts[:i + 1]) if not s.startswith("SELECT")), "")
            print(f"seed {seed}: {sts[i][:600]}\n  after {before[:900]}\n  {sts[0]}\n  minidb {out[i][:400]}\n  sqlite {json.dumps(want[i])[:400]}")
    print(f"{total} statements ({fails} fail in both), {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
