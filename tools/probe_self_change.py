#!/usr/bin/env python3
"""Statements that change a table while they read it, against sqlite3:
INSERT / REPLACE / upsert … SELECT from the same table (through views, WITH,
joins with itself, UNION ALL), UPDATE and DELETE with subqueries over it,
UPDATE … FROM itself, OR IGNORE / OR REPLACE / OR FAIL, RETURNING, unique
columns, generated columns, inside savepoints. The rows hold texts long
enough to live in memory of their own, so one read after its row went shows
(best with --bin ./minidb-check). The table, changes() and
last_insert_rowid() are compared after every statement.
Known difference, left out here: an UPDATE of an AUTOINCREMENT id counts as
used for the next one (SQLite counts only INSERTs, and not those of an
INSERT OR FAIL that failed).

  tools/probe_self_change.py [--bin ./minidb] [--seed N] [--rounds N] [--steps N] [--rows N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LONG = "a text long enough to be stored outside of the row"


def source(r):
    """A FROM item over t with columns id, d, u, x."""
    lo = r.randint(-2, 40)
    w = r.choice([f"id > {lo}", f"id BETWEEN {lo} AND {lo + r.randint(0, 12)}", f"x = {r.randint(0, 6)}", f"u % 3 = {r.randint(0, 2)}",
                  f"d LIKE '%{r.randint(0, 9)}'", f"id IN (SELECT max(id) FROM t GROUP BY x)"])
    return r.choice([
        f"(SELECT id, d, u, x FROM t WHERE {w})",
        f"(SELECT id, d, u, x FROM t WHERE {w})",
        f"(SELECT id, d, u, x FROM v WHERE {w})",
        f"(SELECT a.id, b.d, a.u, b.x FROM t a JOIN t b ON b.id = a.id + {r.randint(0, 3)} WHERE a.{w if w.startswith(('id >', 'id B', 'x', 'u')) else 'id < 9'})",
        f"(SELECT id, d, u, x FROM t WHERE {w} UNION ALL SELECT id + 50, upper(d), u + 500, x FROM t WHERE x = {r.randint(0, 6)})",
        f"(SELECT id, d || '+', u, x + 1 AS x FROM t WHERE {w})",
        f"(SELECT max(id) AS id, max(d) AS d, max(u) AS u, x FROM t WHERE {w} GROUP BY x)",
    ])


def back(r):
    return r.choice(["", "", " RETURNING id, d", " RETURNING *", " RETURNING d || x, (SELECT count(*) FROM s)"])


def change(r, auto):
    k = r.random()
    how = r.choice(["INSERT", "REPLACE", "REPLACE", "INSERT OR REPLACE", "INSERT OR IGNORE", "INSERT" if auto else "INSERT OR FAIL", "INSERT OR ABORT"])
    did, du = r.choice([0, 1, 2, 5, 30, 100]), r.choice([0, 1, 7, 10, 1000])
    src = source(r)
    if k < 0.3:
        ids = r.choice([("id, d, u, x", f"id + {did}, d, u + {du}, x"), ("d, u, x", f"d, u + {du}, x"), ("d, x", "d, x"),
                        ("id, d, u", f"id + {did}, d || '!', u + {du}")])
        return f"{how} INTO t ({ids[0]}) SELECT {ids[1]} FROM {src} AS q ORDER BY q.id, q.d" + back(r)
    if k < 0.45:
        tgt = r.choice(["(id)", "(u)", ""])
        act = r.choice(["NOTHING", "UPDATE SET d = excluded.d", "UPDATE SET d = t.d || '~', x = excluded.x", "UPDATE SET x = (SELECT count(*) FROM t), d = excluded.d WHERE t.x < 5",
                        "UPDATE SET d = (SELECT d FROM t AS y ORDER BY id DESC LIMIT 1)"]) if tgt else "NOTHING"
        return f"INSERT INTO t (id, d, u, x) SELECT id + {did}, d, u + {du}, x FROM {src} AS q WHERE true ORDER BY q.id, q.d ON CONFLICT {tgt} DO {act}" + back(r)
    ors = r.choice(["", "", "", "OR IGNORE ", "OR REPLACE ", "OR FAIL "])
    w = r.choice([f"id > {r.randint(-1, 40)}", f"x = {r.randint(0, 6)}", f"id IN (SELECT id FROM {src})", "u < (SELECT avg(u) FROM t)",
                  f"EXISTS (SELECT 1 FROM t y WHERE y.id = t.id + 1 AND y.x > {r.randint(0, 5)})", f"id = {r.randint(1, 40)}"])
    if k < 0.65:
        sets = r.choice(["d = (SELECT d FROM t y WHERE y.id > t.id ORDER BY y.id LIMIT 1)", "d = d || x", "x = x + 1, d = (SELECT max(d) FROM t)",
                         "u = u + 1", "u = u + 100", "u = NULL", "x = (SELECT count(*) FROM t y WHERE y.x = t.x)", "d = substr(d, 2)", "d = NULL" if auto else "id = id + 100"])
        return f"UPDATE {ors}t SET {sets} WHERE {w}" + back(r)
    if k < 0.75:
        return f"UPDATE {ors}t SET d = q.d, x = q.x FROM {src} AS q WHERE q.id = t.id + {r.randint(0, 2)} AND q.id < 50" + back(r)
    if k < 0.9:
        return f"DELETE FROM t WHERE {w}" + back(r)
    return r.choice(["BEGIN", "SAVEPOINT a", "ROLLBACK TO a", "ROLLBACK TO a", "RELEASE a", "COMMIT", "ROLLBACK", f"DELETE FROM t WHERE id > {r.randint(20, 60)}",
                     "INSERT INTO s SELECT id, d FROM t WHERE id % 5 = 0", "REPLACE INTO s SELECT a, b || 'z' FROM s", "UPDATE s SET a = a + 1"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    ap.add_argument("--steps", type=int, default=60)
    ap.add_argument("--rows", type=int, default=30, help="at most so many rows at first (over 64: kept key lookups)")
    a = ap.parse_args()
    bad = total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        gen = r.choice(["", ", g AS (d || '/' || x) STORED", ", g AS (d || '/' || x)"])
        uniq = r.choice(["UNIQUE", "UNIQUE", "UNIQUE ON CONFLICT REPLACE", ""])
        x = r.choice(["x INT", "x INT NOT NULL ON CONFLICT REPLACE DEFAULT 3"])
        n = r.randint(3, a.rows)
        auto = r.choice(["", " AUTOINCREMENT"])
        setup = [f"CREATE TABLE t (id INTEGER PRIMARY KEY{auto}, d TEXT, u INT {uniq}, {x}{gen})",
                 "CREATE TABLE s (a INTEGER PRIMARY KEY, b TEXT)",
                 r.choice(["CREATE INDEX t_x ON t (x)", "CREATE INDEX t_d ON t (d)", "CREATE UNIQUE INDEX t_du ON t (d, u)", "SELECT 1"]),
                 "CREATE VIEW v AS SELECT id, d, u, x FROM t",
                 "INSERT INTO t (id, d, u, x) VALUES " + ", ".join(f"({i + 1}, '{LONG} {i}', {i * 10}, {r.randint(0, 6)})" for i in range(n))]
        db = sqlite3.connect(":memory:", isolation_level=None)
        sts, want = [], []

        def add(st):
            sts.append(st)
            try:
                want.append([list(z) for z in db.execute(st).fetchall()])
            except (sqlite3.Error, sqlite3.Warning) as e:
                want.append(str(e))
        for st in setup:
            add(st)
        for _ in range(a.steps):
            st = change(r, auto)
            add(st)
            add("SELECT * FROM t ORDER BY id")
            add("SELECT changes(), last_insert_rowid()")
            if db.execute("SELECT count(*), sum(length(d)) > 200000 FROM t").fetchone() > (max(300, 3 * a.rows), 0):
                add(f"DELETE FROM t WHERE id > {a.rows} OR length(d) > 300")
        p = subprocess.run([a.bin, "--json"], input=";\n".join(sts) + ";\n", capture_output=True, text=True, errors="replace")
        out = p.stdout.strip().split("\n")
        if p.returncode or len(out) != len(sts):
            print(f"seed {seed}: exit {p.returncode}, {len(out)} answers for {len(sts)}: {sts[len(out)] if len(out) < len(sts) else ''}\n{p.stderr[:1500]}")
            bad += 1
            continue
        for k, (st, w, got) in enumerate(zip(sts, want, out)):
            total += 1
            g = json.loads(got)
            if isinstance(w, str):
                same = not g["ok"]
            else:
                same = g["ok"] and ("rows" not in g or sorted(map(repr, g["rows"])) == sorted(map(repr, w)))
            if not same:
                bad += 1
                before = next((s for s in reversed(sts[:k + 1]) if s != "SELECT * FROM t ORDER BY id" and s != "SELECT changes(), last_insert_rowid()"), "")
                if isinstance(w, list) and g.get("rows") is not None:
                    w, g = [z for z in w if z not in g["rows"]][:3], [z for z in g["rows"] if z not in w][:3]
                print(f"seed {seed}: {st}\n  after {before}\n  minidb {json.dumps(g)[:400]}\n  sqlite {json.dumps(w)[:400]}")
                break
    print(f"{total} statements, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
