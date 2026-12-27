#!/usr/bin/env python3
"""ALTER TABLE … ADD COLUMN … DEFAULT on tables in a file, whose rows stay as
they are (Column.fill, docs/STORAGE.md): then every statement in a process of
its own, so the table is mostly not read as a whole (in some rounds all in one
process), against sqlite3: lookups,
ranges, scans, joins and changes that read the new columns, indexes on them,
more columns added and dropped, transactions rolled back, vector searches with
conditions on them.

    python3 tools/probe_added_columns.py [--bin ./minidb] [--seed 1] [--rounds 8] [--steps 60]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def default(r):
    typ = r.choice(["INT", "INTEGER", "TEXT", "REAL", "NUMERIC", "", "BLOB"])
    val = r.choice(["7", "'x'", "-1.5", "'12'", "NULL", "'a longer text than seven bytes'", "x'0102'", "0", "''", "3.0"])
    return typ, val


def query(r, cols, n):
    c = r.choice(cols)
    d = r.choice(cols)
    val = r.choice(["7", "'x'", "-1.5", "'12'", "12", "0", "''", "3", "NULL", "'y'", "99"])
    i = r.randrange(1, n + 40)
    return r.choice([
        f"SELECT id, k, {c} FROM t WHERE id = {i}",
        f"SELECT id, {c}, {d} FROM t WHERE k = {r.randrange(60)} ORDER BY id",
        f"SELECT * FROM t WHERE id BETWEEN {i} AND {i + 7}",
        f"SELECT count(*), count({c}), min({c}), max({d}) FROM t",
        f"SELECT {c}, count(*) FROM t GROUP BY {c} ORDER BY 1",
        f"SELECT count(*) FROM t WHERE {c} = {val}",
        f"SELECT count(*) FROM t WHERE {c} IS {val} AND k < 30",
        f"SELECT id FROM t WHERE {c} > {val} ORDER BY id LIMIT 5",
        f"SELECT id, {c} FROM t WHERE {c} IS NOT {val} ORDER BY {c}, id LIMIT 6",
        f"SELECT id, {c} FROM t ORDER BY {c} DESC, id DESC LIMIT 6",
        f"SELECT id, {c} FROM t ORDER BY id DESC LIMIT 3",
        f"SELECT s.id, t.{c} FROM s JOIN t ON t.id = s.t_id WHERE s.id < 20 ORDER BY s.id",
        f"SELECT s.id, t.id, t.{c} FROM s JOIN t ON t.k = s.k AND t.{d} IS {val} WHERE s.id < 6 ORDER BY 1, 2 LIMIT 20",
        f"SELECT count(*) FROM s LEFT JOIN t ON t.id = s.t_id WHERE t.{c} IS {val}",
        f"SELECT typeof({c}), typeof({d}), count(*) FROM t WHERE k BETWEEN 3 AND 9 GROUP BY 1, 2 ORDER BY 1, 2",
        f"SELECT DISTINCT {c} FROM t ORDER BY 1",
        f"SELECT id FROM t WHERE k = {r.randrange(60)} AND {c} = {val} ORDER BY id",
        f"SELECT id FROM t WHERE k = {r.randrange(60)} AND {c} > {val} ORDER BY {c}, id LIMIT 5",
        f"SELECT count(*) FROM t WHERE {c} = {val} AND k IN (3, 4, 5)",
        f"SELECT max({c}) FROM t WHERE k = {r.randrange(60)}",
        f"SELECT {c}, id FROM t WHERE {c} >= {val} ORDER BY {c}, id LIMIT 4",
        f"SELECT count(*) FROM t WHERE {c} BETWEEN {val} AND 50",
        f"SELECT sum(length({c})) FROM t WHERE u > 'u{r.randrange(9)}'",
        f"SELECT (SELECT {c} FROM t WHERE u = 'u{i}'), EXISTS (SELECT 1 FROM t WHERE k = 5 AND {d} = {val})",
    ])


def change(r, cols, n, added):
    c = r.choice(cols)
    val = r.choice(["7", "'x'", "'y'", "NULL", "99", "2.5"])
    i = r.randrange(1, n + 40)
    k = r.random()
    if k < 0.3 or not added:
        typ, dfl = default(r)
        name = "a%d" % len(added)
        nn = r.choice(["", "", " NOT NULL"]) if dfl != "NULL" else ""
        return f"ALTER TABLE t ADD COLUMN {name} {typ}{nn}{r.choice([' DEFAULT ' + dfl] * 4 + ['']) if not nn else ' DEFAULT ' + dfl}", name
    if k < 0.36: return f"ALTER TABLE t DROP COLUMN {r.choice(added)}", None
    if k < 0.46:
        kind = r.choice(["", "", "k_", "_k", "p_"])
        on = {"": c, "k_": "k, " + c, "_k": c + ", k", "p_": f"{c}) WHERE (k < 50"}[kind]
        return f"CREATE INDEX IF NOT EXISTS i{kind}{c} ON t ({on})", None
    if k < 0.48: return f"DROP INDEX IF EXISTS i_{c}", None
    return r.choice([
        f"UPDATE t SET {c} = {val} WHERE id = {i}",
        f"UPDATE t SET {c} = {val} WHERE k = {r.randrange(60)}",
        f"UPDATE t SET k = k + 1 WHERE id BETWEEN {i} AND {i + 5}",
        f"UPDATE OR IGNORE t SET {r.choice(cols)} = {c} WHERE id % 97 = {r.randrange(97)}",
        f"DELETE FROM t WHERE id = {i}",
        f"DELETE FROM t WHERE {c} = {val} AND k = 7",
        f"INSERT OR IGNORE INTO t (id, k, u) VALUES ({i}, 5, 'new{i}'), ({i + n}, 5, 'new{i + n}')",
        f"INSERT OR IGNORE INTO t (id, k, u, {c}) VALUES ({i + 2 * n}, 6, 'more{i}', {val})",
        f"INSERT INTO t (id, k, u) VALUES ({i}, 5, 'up{i}') ON CONFLICT (id) DO UPDATE SET k = k + 1, u = 'v' || id",
        f"BEGIN; ALTER TABLE t ADD COLUMN gone INT DEFAULT 5; UPDATE t SET gone = 6 WHERE id < 9; SELECT sum(gone) FROM t; ROLLBACK",
        f"BEGIN; UPDATE t SET k = 1 WHERE id = {i}; ALTER TABLE t ADD COLUMN both INT DEFAULT 5; SELECT both, count(*) FROM t GROUP BY 1; ALTER TABLE t DROP COLUMN both; COMMIT",
    ]), None


def vectors(a, r):
    """Searches with conditions on added columns: a process each, against one
    process without a file."""
    vec = lambda x: "[" + ", ".join("%.3f" % r.gauss(x, 1) for _ in range(8)) + "]"
    n = r.choice([1500, 5000])
    s = ["CREATE TABLE x (id INTEGER PRIMARY KEY, e VECTOR(8), k INT)"]
    for lo in range(0, n, 500):
        s.append("INSERT INTO x VALUES " + ", ".join("(%d, '%s', %d)" % (i, vec(i % 7), i % 60) for i in range(lo + 1, lo + 501)))
    if r.random() < 0.7: s.append("CREATE VECTOR INDEX xe ON x (e) USING ivf")
    s.append("ALTER TABLE x ADD COLUMN tag TEXT DEFAULT 'old'")
    s.append("ALTER TABLE x ADD COLUMN num INT NOT NULL DEFAULT 3")
    for _ in range(12):
        s.append(r.choice([f"UPDATE x SET tag = 'new' WHERE id = {r.randrange(n)}", f"UPDATE x SET num = {r.randrange(9)} WHERE k = {r.randrange(60)}", f"INSERT OR IGNORE INTO x (id, e, k) VALUES ({n + r.randrange(1, 99)}, '{vec(3)}', 4)"] +
                          [f"SELECT id, tag, num FROM x {w} ORDER BY vec_distance_{f}(e, '{vec(r.randrange(7))}') LIMIT 5" for w in ("", "WHERE tag = 'old'", "WHERE tag = 'new'", "WHERE num = 3", "WHERE num <> 3 AND k < 30") for f in ("cosine", "l2")]))
    want = subprocess.run([a.bin, "--json"], input=";\n".join(s) + ";\n", capture_output=True, text=True).stdout.splitlines()
    bad = 0
    with tempfile.TemporaryDirectory() as d:
        first = next(i for i, x in enumerate(s) if x.startswith("ALTER"))
        ask = lambda q: subprocess.run([a.bin, "--json", os.path.join(d, "x.db")], input=q + ";\n", capture_output=True, text=True).stdout.splitlines()
        ask(";\n".join(s[:first]))
        for q, w in zip(s[first:], want[first:]):
            g = ask(q)
            if g != [w] and not bad:
                bad = 1
                print("WRONG, vectors: %s\n   in memory %s\n   file      %s" % (q[:200], w[:300], str(g)[:300]))
    return len(s) - first, bad


def norm(rows): return [[{"blob": v.hex()} if isinstance(v, bytes) else v for v in x] for x in rows]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=8)
    ap.add_argument("--steps", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0, help="default: 3000 to 30000")
    a = ap.parse_args()
    total = bad = 0
    for seed in range(a.rounds):
        r = random.Random(a.seed * 1000 + seed)
        n = a.rows or r.choice([3000, 9000, 30000])
        load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, k INT, u TEXT UNIQUE, w REAL)", "CREATE TABLE s (id INTEGER PRIMARY KEY, t_id INT, k INT)",
                f"INSERT INTO t WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < {n}) SELECT i, i * 7919 % 60, 'u' || i, i / 4.0 FROM c",
                f"INSERT INTO s WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 400) SELECT i, i * 104729 % {n + 50}, i % 60 FROM c", "CREATE INDEX t_k ON t (k)"]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load: db.execute(s)
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "t.db")
            ask = lambda s: subprocess.run([a.bin, "--json", path], input=s + ";\n", capture_output=True, text=True)
            one = subprocess.Popen([a.bin, "--json"] + ([path] if r.random() < 0.7 else []), stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) if r.random() < 0.35 else None
            if one:  # (all in one process, which has read the table)
                one.stdin.write(";\n".join(load) + ";\n")
                one.stdin.flush()
                for _ in load: one.stdout.readline()
            else:
                ask(";\n".join(load))
            cols, added, done = ["k", "u", "w"], [], []
            for _ in range(a.steps):
                new = None
                s = query(r, cols + added * 3, n)
                if not added or r.random() < 0.3:
                    s, new = change(r, cols + added * 3, n, added)
                done.append(s)
                want = []
                for q in s.split("; "):
                    try: want.append(norm(db.execute(q)))
                    except sqlite3.Error as e: want.append("error: " + str(e))
                if new and want == [[]]: added.append(new)
                if s.startswith("ALTER TABLE t DROP") and want == [[]]: added.remove(s.split()[-1])
                if one:
                    one.stdin.write(s.replace("; ", ";\n") + ";\n")
                    one.stdin.flush()
                    answer, code, errors = "".join(one.stdout.readline() for _ in want), one.poll(), ""
                    if code is not None: errors = one.stderr.read()
                else:
                    p = ask(s.replace("; ", ";\n"))
                    answer, code, errors = p.stdout, p.returncode, p.stderr
                got = [json.loads(x) for x in answer.splitlines()]
                total += 1
                same = not code and len(got) == len(want)
                for g, w in zip(got, want):
                    same = same and (not g["ok"] if isinstance(w, str) else g["ok"] and g.get("rows", []) == w)
                if not same:
                    bad += 1
                    print("WRONG round %d (%d rows): %s\n   sqlite3 %s\n   minidb  %s %s" % (seed, n, s, str(want)[:300], answer[:300], errors[:600]))
                    print("   before: " + "; ".join(x for x in done if not x.startswith("SELECT"))[-900:])
                    break
            if one:
                one.stdin.close()
                one.wait()
            t, b = vectors(a, r)
            total, bad = total + t, bad + b
            p = ask("PRAGMA integrity_check")
            if '"ok"]]' not in p.stdout and bad == 0:
                bad += 1
                print("integrity_check round %d: %s" % (seed, p.stdout[:300]))
    print("%d statements in processes of their own, %d wrong" % (total, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
