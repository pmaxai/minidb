#!/usr/bin/env python3
"""Queries on tables still in the file must answer as on tables in memory.

A database file with a few tables of 5000 to 9000 rows; random queries
that need few rows (rowid lookups, ranges, IN lists, LIMIT, joins by
rowid, subqueries run per row, aggregates over ranges, wrong ones). Each batch runs in
a fresh process, where the tables are read only as far as a query needs
(cold.c), and in one that reads every table first. Answers must be equal,
in order too. Some batches change rows on the way.

  tools/probe_cold.py [--bin ./minidb] [--rounds N] [--seed N]
"""
import argparse
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def setup(r):
    n = [r.randint(5000, 9000) for _ in range(3)]
    word = "CASE x % 5 WHEN 0 THEN 'red' WHEN 1 THEN 'Blue' WHEN 2 THEN NULL WHEN 3 THEN '' ELSE 'w' || (x % 97) END"
    s = ["CREATE TABLE a (id INTEGER PRIMARY KEY, n INTEGER, t TEXT, r REAL)",
         "CREATE TABLE b (k INTEGER, v TEXT, aid INTEGER, x)",
         "CREATE TABLE c (id INTEGER PRIMARY KEY, aid INTEGER, bid INTEGER, e VECTOR(3), body TEXT)",
         "CREATE INDEX a_n ON a (n)", "CREATE INDEX b_aid ON b (aid, k)", "CREATE INDEX a_t ON a (t)", "CREATE TABLE small (id INTEGER PRIMARY KEY, aid)",
         f"WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < {n[0]}) "
         f"INSERT INTO a SELECT x * {r.choice([1, 1, 3])} - {r.choice([0, 100])}, x * 7919 % 1000, {word}, x / 8.0 FROM s",
         f"WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < {n[1]}) "
         f"INSERT INTO b SELECT x % 50, {word}, x * 31 % {n[0]}, CASE x % 3 WHEN 0 THEN x WHEN 1 THEN x / 2.0 ELSE '' || x END FROM s",
         f"WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < {n[2]}) INSERT INTO c "
         f"SELECT x, x * 17 % {n[0]}, x * 13 % {n[1]}, vector('[' || (x % 10) || ', ' || (x % 7) || ', 1]'), "
         f"{word} || printf('%0*d', {r.choice([10, 10, 6000])}, x) FROM s",
         "INSERT INTO small VALUES (1, 5), (2, 4000), (3, NULL), (4, '77'), (5, 8.0), (6, 8.5), (7, 99999999)",
         "CREATE TABLE mid (id INTEGER PRIMARY KEY, aid INTEGER, grp INTEGER, name TEXT, sid INTEGER)", "CREATE INDEX c_aid ON c (aid)",
         f"WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < {r.choice([40, 400, 3000])}) "
         f"INSERT INTO mid SELECT x, CASE WHEN x % 7 = 0 THEN NULL ELSE x * 97 % {n[0]} END, x % 20, 'm' || (x % 11), x % 9 FROM s"]
    return s


def key(r):
    return r.choice([str(r.randint(-120, 9500)), str(r.randint(1, 5000)), str(r.randint(1, 5000)), f"'{r.randint(1, 5000)}'",
                     f"{r.randint(1, 5000)}.0", f"{r.randint(1, 5000)}.5", "NULL", f"{r.randint(1, 60)} * 80", "9223372036854775807",
                     "-9223372036854775808", "1e300", "-1e300"])


def term(r, col):
    k = r.random()
    if k < 0.3:
        return r.choice([f"{col} = {key(r)}", f"{key(r)} = {col}"])
    if k < 0.45:
        return f"{col} IN ({', '.join(key(r) for _ in range(r.randint(1, 6)))})"
    if k < 0.7:
        lo = r.randint(-120, 9000)
        return f"{col} BETWEEN {r.choice([lo, lo - 0.5])} AND {lo + r.choice([0, 3, 40, 400, 5000])}"
    if k < 0.85:
        return f"{col} {r.choice(['>', '>=', '<', '<='])} {key(r)}"
    lo = r.randint(-120, 9000)
    return f"{col} > {lo} AND {lo + r.randint(0, 300)} >= {col}"


def extra(r, p):
    return r.choice(["", "", "", f" AND {p}n > 400", f" AND {p}t IS NOT NULL", f" OR {p}n = 7", f" AND {p}t LIKE 'w%'"])


def tail(r, cols):
    s = ""
    if r.random() < 0.5:
        s += f" ORDER BY {r.choice(cols)}{r.choice(['', ' DESC'])}"
        if r.random() < 0.4:
            s += f", {r.choice(cols)}"
        s += f", {cols[0]}"  # (which of equal rows is first may depend on the way they are found)
    if r.random() < 0.5:
        s += f" LIMIT {r.choice([0, 1, 3, 10, 200, 5000, -1])}"
        if r.random() < 0.3:
            s += f" OFFSET {r.choice([0, 1, 5, 4000])}"
    return s


def by_index(r):
    """Queries that column indexes answer; order fixed by the query, or
    compared as sets (which way an unordered scan goes is not fixed)."""
    v = lambda: r.choice([str(r.randint(-5, 1005)), str(r.randint(0, 999)), f"'{r.randint(0, 999)}'", f"{r.randint(0, 999)}.5",
                          "NULL", "1e10"])
    x = lambda: r.choice(["'red'", "'w4'", "''", "'Blue'", "'w'", "NULL", "5"])
    k = r.random()
    end = r.choice(["", "", " ORDER BY n, id", " ORDER BY id DESC LIMIT 4", " ORDER BY n DESC, id DESC LIMIT 7"])
    if k < 0.2:
        return f"SELECT id, n, t FROM a WHERE n = {v()}{r.choice(['', ' AND r > 100', ' AND id > 2000'])}{end}"
    if k < 0.3:
        return f"SELECT * FROM a WHERE n IN ({', '.join(v() for _ in range(r.randint(1, 5)))}){end}"
    if k < 0.45:
        lo = r.randint(-5, 1000)
        return (f"SELECT id, n FROM a WHERE n {r.choice(['>', '>='])} {lo} AND n {r.choice(['<', '<='])} {lo + r.choice([0, 3, 40])}{end}")
    if k < 0.55:
        return r.choice([f"SELECT id, t FROM a WHERE t = {x()} ORDER BY id", f"SELECT count(*), min(id) FROM a WHERE t BETWEEN {x()} AND {x()}",
                         f"SELECT rowid, k FROM b WHERE aid = {v()} ORDER BY k, rowid", f"SELECT v FROM b WHERE aid = {v()} AND k > 20 ORDER BY v"])
    if k < 0.75:
        d = r.choice(["", " DESC"])
        return f"SELECT id, n, r FROM a ORDER BY n{d}, id{d} LIMIT {r.choice([1, 5, 30, 300])}{r.choice(['', ' OFFSET 3'])}"
    if k < 0.85:
        return f"SELECT id, t FROM a ORDER BY t{r.choice(['', ' DESC'])} LIMIT {r.choice([1, 5])}" if r.random() < 0.3 else \
            f"SELECT rowid, aid, k FROM b ORDER BY aid, k, rowid LIMIT {r.choice([2, 40])}"
    jn = r.choice(["JOIN", "LEFT JOIN"])
    return r.choice([
        f"SELECT a.id, b.rowid, b.k FROM a {jn} b ON b.aid = a.id WHERE {term(r, 'a.id')} ORDER BY a.id, b.k, b.rowid",
        f"SELECT a.id, q.id FROM a {jn} a q ON q.n = a.n WHERE a.id = {r.randint(1, 5000)} ORDER BY q.id",
        f"SELECT s.id, b.rowid FROM small s {jn} b ON b.aid = s.aid ORDER BY s.id, b.rowid",
        f"SELECT s.id, a.id FROM small s {jn} a ON a.n = s.aid ORDER BY s.id, a.id",
        f"SELECT c.id, a.t, b.k FROM c JOIN a ON a.id = c.aid JOIN b ON b.aid = a.id WHERE c.id = {r.randint(1, 5000)} ORDER BY b.rowid"])


def fused(r):
    """Rows of a named only by an OR over tables joined to it, as in the
    hybrid search of SPEC; also ORs that do not name them."""
    few = lambda: r.choice([
        f"(SELECT id, n AS s FROM a WHERE id BETWEEN {r.randint(1, 4000)} AND {r.randint(1, 4000)} ORDER BY id LIMIT {r.randint(0, 40)})",
        f"(SELECT aid AS id, k AS s FROM b WHERE rowid < {r.randint(1, 60)})", "(SELECT aid AS id, id AS s FROM small)",
        f"(SELECT DISTINCT n AS id, 1 AS s FROM a WHERE id < {r.randint(1, 60)})"])
    test = lambda t: r.choice([f"{t}.id IS NOT NULL"] * 4 + [f"{t}.s > 2", f"{t}.id = a.id", f"3 < {t}.s AND a.n > 5", f"a.id = {r.randint(1, 5000)}",
                                                             f"{t}.s IS NULL", f"{t}.id + 1 > 3", f"a.n = {r.randint(1, 900)}"])
    on = lambda t: r.choice([f"{t}.id = a.id"] * 4 + [f"a.id = {t}.id AND a.n > 100", f"{t}.id = a.n", f"{t}.id = a.id + 1", f"{t}.id = a.r"])
    j = lambda: r.choice(["LEFT JOIN", "LEFT JOIN", "LEFT JOIN", "JOIN"])
    w = r.choice([f"{test('x')} OR {test('y')}"] * 4 + [f"({test('x')} OR {test('y')}) AND a.t IS NOT NULL", test("x"),
                                                         f"{test('x')} OR {test('y')} OR {test('x')}", f"NOT ({test('x')} OR {test('y')})"])
    if r.random() < 0.8:
        return f"SELECT a.id, x.s, y.s, a.n FROM a {j()} {few()} x ON {on('x')} {j()} {few()} y ON {on('y')} WHERE {w} ORDER BY a.id, x.s, y.s LIMIT 300"
    return f"SELECT a.id, x.s, y.s, a.n FROM {few()} x {j()} a ON {on('x')} {j()} {few()} y ON {on('y')} WHERE {w} ORDER BY a.id, x.s, y.s LIMIT 300"


def nested(r):
    """Subqueries run for each row, whose rows in the file are let go after
    each run while their results stay."""
    n = r.randint(1, 5000)
    outer = r.choice([f"a WHERE a.id BETWEEN {n} AND {n + r.choice([4, 40, 90, 400])}", f"a WHERE a.n = {r.randint(0, 999)}",
                      "(SELECT id, aid AS n, 'x' AS t FROM small) a WHERE 1"])
    scalar = lambda: r.choice([
        "(SELECT count(*) FROM b WHERE b.aid = a.id)", "(SELECT v FROM b WHERE b.aid = a.id ORDER BY b.rowid DESC LIMIT 1)",
        f"(SELECT max(v) FROM b WHERE aid = a.id AND k > (SELECT min(k) FROM b WHERE aid = {r.randint(1, 5000)}))",
        "(SELECT q.t FROM a q WHERE q.id = a.n + 1)", f"(SELECT q.id || t || (SELECT v FROM b WHERE b.rowid = {n}) FROM a q WHERE q.n = a.n ORDER BY q.id LIMIT 1)",
        f"(SELECT group_concat(v) FROM (SELECT v FROM b WHERE aid = a.id AND k IN (SELECT n FROM a WHERE id < {r.randint(1, 60)}) ORDER BY rowid))",
        "(SELECT sum(r) FROM a q JOIN b ON b.rowid = q.id WHERE q.n = a.n)", "(SELECT substr(body, 1, 8) FROM c WHERE c.id = a.id)"])
    cond = lambda: r.choice([
        "EXISTS (SELECT 1 FROM b WHERE b.aid = a.id)", "NOT EXISTS (SELECT 1 FROM b WHERE b.aid = a.id)", "a.n IN (SELECT k FROM b WHERE b.aid = a.id)",
        "EXISTS (SELECT 1 FROM b WHERE b.aid = a.id AND k > 25)", "a.t IN (SELECT q.t FROM a q WHERE q.n = a.n AND q.id <> a.id)",
        "a.t = (SELECT v FROM b WHERE b.rowid = a.id)", f"EXISTS (SELECT 1 FROM b WHERE b.aid = a.id AND EXISTS (SELECT 1 FROM a q WHERE q.n = b.k AND q.t = '{r.choice(['red', 'w4'])}'))",
        f"a.id NOT IN (SELECT aid FROM b WHERE k = {r.randint(0, 50)})"])
    s = f"SELECT a.id, {', '.join(scalar() for _ in range(r.randint(1, 3)))} FROM {outer}"
    if r.random() < 0.5:
        s += f" AND {cond()}"
    return s + " ORDER BY a.id" + r.choice(["", "", " LIMIT 10"])


def chain(r):
    """Joins of several tables where conditions on the small ones, or on one
    large one, leave few rows of the others."""
    links = [("small", "mid", ["mid.sid = small.id", "small.id = mid.sid", "mid.grp = small.id"]), ("mid", "a", ["a.id = mid.aid", "mid.aid = a.id", "a.n = mid.id", "a.n = mid.grp"]),
             ("a", "b", ["b.aid = a.id", "b.rowid = a.id", "a.id = b.aid AND b.k = a.n % 50"]), ("a", "c", ["c.aid = a.id", "c.id = a.id", "c.aid = a.id AND c.id < 4000"]),
             ("b", "mid", ["mid.aid = b.aid", "b.aid = mid.aid"]), ("mid", "c", ["c.id = mid.aid", "c.aid = mid.aid AND mid.grp < 5"])]
    tables = [r.choice(["small", "mid", "a", "b", "c"])]
    frm = tables[0]
    for _ in range(r.choice([1, 2, 2, 3])):
        way = [(y if x in tables else x, on) for x, y, on in links if (x in tables) != (y in tables)]
        if not way:
            break
        t, on = r.choice(way)
        on = r.choice(on)
        if r.random() < 0.15:
            on += " AND " + r.choice({"small": ["small.id < 5"], "mid": ["mid.grp = 3", "mid.name = 'm4'"], "a": ["a.n < 40", "a.t IS NOT NULL"], "b": ["b.k = 7"], "c": ["c.bid > 50"]}[t])
        frm += f" {r.choice(['JOIN', 'JOIN', 'JOIN', 'LEFT JOIN'])} {t} ON {on}"
        tables.append(t)
    conds = {"small": ["small.id = 2", "small.id IN (1, 4, 5)", "small.aid IS NOT NULL", "small.aid IS NULL"],
             "mid": ["mid.grp = 3", "mid.name = 'm4' AND mid.grp IN (1, 2)", "mid.id < 12", "mid.sid = 4", "mid.id IS NULL", "coalesce(mid.grp, 3) = 3", f"mid.id = {r.randint(1, 400)}"],
             "a": [f"a.id IN ({r.randint(1, 5000)}, {r.randint(1, 5000)}, 7)", f"a.n = {r.randint(0, 999)}", f"a.id BETWEEN {r.randint(1, 4000)} AND 4100", "a.id IS NULL", "a.t = 'w4'", "a.t IS NULL AND a.n < 30"],
             "b": [f"b.aid = {r.randint(1, 5000)}", f"b.rowid = {r.randint(1, 5000)}", "b.k IS NULL", f"b.aid IN ({r.randint(1, 5000)}, {r.randint(1, 5000)}) AND b.k > 20", "b.v = 'red'"],
             "c": [f"c.id = {r.randint(1, 5000)}", f"c.aid = {r.randint(1, 5000)}", "c.id IS NULL", f"c.id < {r.randint(1, 60)}"]}
    w = [r.choice(conds[t]) for t in tables if r.random() < 0.5] or [r.choice(conds[r.choice(tables)])]
    if r.random() < 0.1:
        w = [" OR ".join(w)]
    ids = [f"{t}.rowid" for t in tables]
    return f"SELECT {', '.join(ids)} FROM {frm} WHERE {' AND '.join(w)} ORDER BY {', '.join(ids)} LIMIT 500"


def query(r):
    if r.random() < 0.2:
        return chain(r)
    if r.random() < 0.15:
        return nested(r)
    if r.random() < 0.35:
        return by_index(r)
    if r.random() < 0.15:
        return fused(r)
    k = r.random()
    if k < 0.25:
        cols = r.choice(["*", "id, n", "count(*), sum(n), min(t)", "rowid, t", "DISTINCT t", "max(id)", "n, count(*)"])
        g = " GROUP BY n" if cols.startswith("n,") else ""
        w = f" WHERE {term(r, r.choice(['id', 'rowid', 'a.id']))}{extra(r, '')}"
        return f"SELECT {cols} FROM a{w}{g}" + ("" if "count" in cols or "max" in cols or "DISTINCT" in cols else tail(r, ["id", "n", "t", "r"]))
    if k < 0.35:
        return f"SELECT {r.choice(['*', 'k, v', 'v', 'rowid'])} FROM b{tail(r, ['rowid', 'k', 'v'])}"
    if k < 0.42:
        return f"SELECT rowid, * FROM b WHERE {term(r, 'rowid')}{tail(r, ['rowid', 'k'])}"
    if k < 0.5:
        return (f"SELECT id, substr(body, 1, 9) FROM c WHERE {term(r, 'id')} "
                f"ORDER BY vec_distance_{r.choice(['l2', 'cosine'])}(e, vector('[1, 2, 3]')), id LIMIT {r.randint(1, 20)}")
    if k < 0.78:
        jk = r.choice(["JOIN", "LEFT JOIN", "JOIN", ","])
        x, y, on = r.choice([("a", "b", "b.rowid = a.id"), ("c", "a", "a.id = c.aid"), ("c", "a", "a.id = c.aid + 1"),
                             ("b", "a", "a.id = b.aid"), ("a", "c", "c.aid = a.id"), ("small", "a", "a.id = small.aid"),
                             ("small", "c", "c.id = small.aid * 2"), ("b", "a", "a.id = b.x")])
        w = [term(r, f"{x}.rowid")] if r.random() < 0.85 else []
        if r.random() < 0.2:
            w.append(term(r, f"{y}.rowid"))
        if jk == ",":
            w.append(on)
        q = f"SELECT {x}.rowid, {y}.rowid, {x}.*" if x != "c" else f"SELECT c.id, {y}.rowid, c.aid"
        q += f" FROM {x} {jk} {y}" + (f" ON {on}" if jk != "," else "")
        if x == "c" and r.random() < 0.4:
            q += f" {r.choice(['JOIN', 'LEFT JOIN'])} b ON b.rowid = c.bid"
        if w:
            q += " WHERE " + " AND ".join(w)
        return q + tail(r, [f"{x}.rowid", f"{y}.rowid"]) if w or r.random() < 0.3 else q + " LIMIT 5"
    if k < 0.86:
        return (f"SELECT id, (SELECT max(k) FROM b WHERE b.rowid = a.id), (SELECT n FROM a q WHERE q.id = a.n) "
                f"FROM a WHERE {term(r, 'id')} LIMIT {r.randint(1, 80)}")
    if k < 0.9:
        return f"SELECT count(*) FROM a WHERE {term(r, 'id')} AND id IN (SELECT aid FROM c WHERE {term(r, 'id')})"
    if k < 0.94:
        return f"WITH q AS (SELECT * FROM a WHERE {term(r, 'id')}) SELECT q.id, b.v FROM q JOIN b ON b.rowid = q.id"
    if k < 0.97:
        return f"SELECT id, sum(n) OVER (ORDER BY id) FROM a WHERE {term(r, 'id')} LIMIT 50"
    if k < 0.98:
        return f"SELECT {r.choice(['count(*)', 'max(id)', 'min(id), max(rowid)', 'max(id), n', 'count(*) AS c', 'min(id), count(*)', 'max(n)'])} FROM a"
    return r.choice([f"SELECT nope FROM a WHERE {term(r, 'id')}", f"SELECT abs(-9223372036854775808) FROM a WHERE {term(r, 'id')}",
                     f"SELECT id FROM a WHERE id = 1/0 OR {term(r, 'id')}", "SELECT * FROM a LIMIT 'x'"])


def write(r):
    i = r.randint(1, 9000)
    return r.choice([f"DELETE FROM a WHERE id BETWEEN {i} AND {i + 5}", f"UPDATE a SET n = n + 1 WHERE id = {i}",
                     f"INSERT INTO b VALUES (1, 'new', {i}, 2)", "BEGIN", "COMMIT", "ROLLBACK",
                     f"INSERT OR REPLACE INTO a VALUES ({i}, 1, 'z', 0)", "INSERT INTO a (n) VALUES (5)"])


def run(binary, db, sql):
    p = subprocess.run([binary, "--json", db], input=(";\n".join(sql) + ";\n").encode(), stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE)
    out = p.stdout.decode(errors="replace").split("\n")[:-1]
    if p.returncode or len(out) != len(sql):
        print(f"exit code {p.returncode}, {len(out)} answers for {len(sql)}: {p.stderr.decode()[-1500:]}")
        return None
    return out


def same_set(q, x, y):
    # (rows equal in ORDER BY … DESC: an index walked backwards gives them
    # from the last rowid, a range of rowids that is sorted from the first)
    ties = re.search(r"\bid BETWEEN .* ORDER BY \w+ DESC$", q)
    if ("ORDER BY" in q and not ties) or ("LIMIT" in q and "LIMIT -1" not in q):
        return False
    x, y = json.loads(x), json.loads(y)
    if "rows" not in x or "rows" not in y:
        return False
    x["rows"].sort(key=json.dumps)
    y["rows"].sort(key=json.dumps)
    return x == y


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--batches", type=int, default=25)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    bad = total = 0
    load = ["SELECT count(*) FROM a x, a y WHERE x.r = y.r + 1000000", "SELECT count(*) FROM b x, b y WHERE x.v = y.k || 'nope'",
            "SELECT count(*) FROM c x, c y WHERE x.body = y.id || 'nope'"]  # (joins no index can help)
    with tempfile.TemporaryDirectory() as tmp:
        for seed in range(a.seed, a.seed + a.rounds):
            r = random.Random(seed)
            db = os.path.join(tmp, "x.db")
            if os.path.exists(db):
                os.unlink(db)
            out = run(a.bin, db, setup(r))
            if not out or any('"ok": false' in x[:12] for x in out):
                print("setup failed:", out)
                return 1
            for batch in range(a.batches):
                changes = r.random() < 0.4
                sql = [query(r) if not changes or r.random() < 0.8 else write(r) for _ in range(r.choice([1, 3, 12]))]
                db2 = os.path.join(tmp, "y.db")
                shutil.copy(db, db2)
                cold, warm = run(a.bin, db, ["SELECT 1"] * len(load) + sql), run(a.bin, db2, load + sql)
                if cold is None or warm is None:
                    print(f"seed {seed}: {sql}")
                    return 1
                for q, x, y in zip(sql, cold[len(load):], warm[len(load):]):
                    total += 1
                    if x != y and not same_set(q, x, y):
                        bad += 1
                        print(f"seed {seed} batch {batch}: {q}\n  cold {x[:300]}\n  warm {y[:300]}")
                        break
    print(f"{total} statements, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
