#!/usr/bin/env python3
"""Grouped joins of a large table with others that have one row at most for
each of its rows (src/starjoin.c: they run on the large table alone, with
lookups whose values are kept): keys by rowid, by a UNIQUE text and by columns that only happen to be unique, tables that
hang on others, keys without a partner and NULLs, INNER and LEFT JOIN,
conditions on any of them, all aggregates, HAVING, ORDER BY … LIMIT, columns
outside of aggregates; and between the queries changes to all tables, some
rolled back, since what is kept depends on both.
REALs are compared to 1e-9, groups without ORDER BY as sets.

    python3 tools/probe_star_join.py [--bin ./minidb] [--seed 1] [--rounds 12]
"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

from probe_key_filter import norm, same


def setup(r, rows):
    nd, ne, nf = r.choice([20, 200, 800]), r.choice([5, 40]), r.choice([10, 100])
    v = lambda x: "NULL" if r.random() < 0.05 else str(x)
    t = lambda x: "NULL" if r.random() < 0.05 else "'%s'" % x
    out = ["CREATE TABLE s (id INTEGER PRIMARY KEY, d INT, f %s, code TEXT, n INT, x REAL, w TEXT, z)" % r.choice(["INT", "INTEGER", "REAL", "NUMERIC"]),
           "CREATE TABLE d (id INTEGER PRIMARY KEY, e INT, cat TEXT, price REAL, code TEXT UNIQUE, m)",
           "CREATE TABLE e (id INTEGER PRIMARY KEY, region TEXT%s, k INT)" % r.choice(["", " COLLATE NOCASE", " NOT NULL DEFAULT 'q'"]),
           "CREATE TABLE f (k INTEGER PRIMARY KEY, name TEXT, e INT)"]
    if r.random() < 0.35:  # (no key is declared; a change may make two rows with the same value)
        some = r.choice(["INT", "INTEGER", "NUMERIC"])
        out = [out[0]] + [s.replace("INTEGER PRIMARY KEY", some).replace(" UNIQUE", "") if r.random() < 0.8 else s for s in out[1:]]
    step = r.choice([1, 1, 3])  # (rowids with gaps)
    ins = lambda name, vals: ["INSERT INTO %s VALUES %s" % (name, ", ".join(vals[i:i + 2000])) for i in range(0, len(vals), 2000)]
    if r.random() < 0.3: out[1] = out[1].replace("cat TEXT", "cat TEXT COLLATE NOCASE")
    if r.random() < 0.3: out[3] = out[3].replace("name TEXT", "name TEXT COLLATE NOCASE")
    if r.random() < 0.2: out[0] = out[0].replace("w TEXT", "w TEXT COLLATE NOCASE")
    blobs = r.random() < 0.2  # (in the place of some keys)
    code = lambda i: "CAST('c%d' AS BLOB)" % i if blobs and i % 17 == 0 else "'c%d'" % i
    out += ins("d", ["(%d, %s, %s, %.2f, %s, %s)" % (i * step, v(r.randrange(ne + 2)), t("cat%d" % r.randrange(9)), r.random() * 50, code(i), r.choice(["1", "2.5", "'t'", "NULL"])) for i in range(1, nd + 1)])
    out += ins("e", ["(%d, '%s%d', %d)" % (i, r.choice("rR"), r.randrange(6), r.randrange(20)) for i in range(1, ne + 1)])
    out += ins("f", ["(%d, 'n%d', %d)" % (i, r.randrange(12), r.randrange(ne)) for i in range(1, nf + 1)])
    out += ins("s", ["(%d, %s, %s, %s, %s, %.3f, 'w%d', %s)" % (i, v(r.randrange(nd * step + 5)), v(r.randrange(nf + 3)), "NULL" if r.random() < 0.05 else code(r.randrange(nd + 9)), v(r.randrange(100)), r.random() * 100 - 20, r.randrange(30),
                                                               r.choice(["1", "2.5", "'q'", "x'01'", "NULL"])) for i in range(1, rows + 1)])
    out += ["CREATE TABLE p (a TEXT, b TEXT COLLATE NOCASE)", "INSERT INTO p VALUES ('CAT1', 'CAT2'), ('cat3', 'cat3'), ('N1', 'N5'), ('n2', 'n7'), ('R1', 'R2'), ('r3', 'r3'), ('W4', 'W5'), ('w6', 'w7')%s" % r.choice(["", ", (NULL, 'x')"])]
    if r.random() < 0.3: out.append("CREATE INDEX ix ON %s" % r.choice(["s (d)", "s (n)", "d (cat)", "s (code)", "e (region)"]))
    return out


def one(r, t):
    """The same as a scalar subquery: a value of the row of d (e, f) that
    belongs to s's row."""
    if t == "d":
        on = r.choice(["d.id = s.d", "id = s.d", "s.d = d.id", "code = s.code", "d.id = s.n + 1", "d.code = 'c' || s.n", "id = s.x"])
        c = r.choice(["cat", "cat", "price", "m", "id", "d.code", "upper(cat)", "price * s.n", "coalesce(cat, 'x')", "e", "1", "price > 20"])
        rest = r.choice(["", "", "", " AND price > 20", " AND cat <> 'cat2'", " AND e < s.n", " AND (m IS NULL OR price < 30)"])
    elif t == "e":
        on, c, rest = "id = s.n % 9", r.choice(["region", "k", "e.id", "region || k"]), r.choice(["", " AND k > 5", " AND region > 'r2'"])
    else:
        on, c, rest = r.choice(["k = s.f", "f.k = s.f", "k = s.z"]), r.choice(["name", "k", "e"]), r.choice(["", " AND e > 2"])
    if r.random() < 0.12: return "EXISTS (SELECT %s FROM %s WHERE %s%s)" % (c, t, on, rest)
    return "(SELECT %s FROM %s WHERE %s%s%s)" % (c, t, on, rest, r.choice(["", "", " LIMIT 1"]))


def query(r):
    j = lambda: r.choice(["JOIN", "JOIN", "LEFT JOIN"])
    frm, on = "s", []
    use = []
    subs = r.random() < 0.4
    if subs: use += r.sample(["d", "d", "e", "f"], r.choice([1, 2]))
    if subs and r.random() < 0.8: pass
    elif not subs and r.random() < 0.75:
        frm += " %s d ON %s" % (j(), r.choice(["d.id = s.d", "s.d = d.id", "d.code = s.code", "d.id = s.n + 1", "d.code = 'c' || s.n"]))
        use.append("d")
        if r.random() < 0.5:
            frm += " %s e ON e.id = d.e" % j()
            use.append("e")
    if (not use or r.random() < 0.4) and "f" not in use and not (subs and r.random() < 0.8):
        frm += " %s f ON f.k = s.f" % j()
        use.append("f")
        if "e" not in use and not subs and r.random() < 0.4:
            frm += " %s e ON %s" % (j(), r.choice(["e.id = f.e", "e.id = f.e + 1", "f.e = e.id AND e.k > 3"]))
            use.append("e")
    cols = {"s": ["s.w", "s.n", "s.x", "s.z", "s.d"], "d": ["d.cat", "d.price", "d.m", "d.id", "d.code"], "e": ["e.region", "e.k", "e.id"], "f": ["f.name", "f.k"]}
    if subs:
        joined = {"f"} if " f ON" in frm else set()
        for t in "def":
            if t not in joined: cols[t] = [one(r, t) for _ in range(3)]
    some = lambda: r.choice(cols[r.choice(use + use + ["s"])])
    num = lambda: "s.x + " + some() if subs and r.random() < 0.3 else r.choice(["s.n", "s.x"]) if subs else r.choice(["s.n", "s.x", "s.x"] + [c for c in ("d.price", "e.k") if c[0] in use] + ["s.n * %s" % c for c in ("d.price", "e.k") if c[0] in use])
    conds = {"s": ["s.n < 60", "s.x > 0", "s.w <> 'w3'", "s.id % 3 > 0", "s.z IS NOT NULL"], "d": ["d.cat <> 'cat1'", "d.price > 10", "d.m IS NOT 1", "d.id IS NULL", "d.cat IN ('cat1', 'cat2', 'cat3', 'cat4', 'cat5')", "d.price < s.x + 30"],
             "e": ["e.region < 'r4'", "e.k BETWEEN 2 AND 18", "e.region IS NOT NULL"], "f": ["f.name <> 'n2'", "f.k > 3", "f.name LIKE 'n1%' OR s.n > 10"]}
    if subs:
        for t in "def":
            if t not in joined: conds[t] = ["%s %s" % (one(r, t), x) for x in ("IS NOT NULL", "> 10", "= 'cat3'", "IN ('r1', 'cat2', 'n4', 7)", "< s.x")]
    for t, c in (("s", "s.w"), ("d", "d.cat"), ("e", "e.region"), ("f", "f.name")):  # (which collation counts: the one of the column on the left)
        if c in cols[t]:
            conds[t] += [x % c for x in ("%s IN (SELECT a FROM p)", "%s IN (SELECT b FROM p)", "lower(%s) IN (SELECT b FROM p)", "%s NOT IN (SELECT a FROM p WHERE a IS NOT NULL)", "%s IN (SELECT +b FROM p)", "%s > 'CAT3'", "'N3' < %s", "%s COLLATE NOCASE IN ('CAT1', 'N1', 'W1', 'R1')")]
            conds[t] += ["%s = %s" % ((c, x) if r.random() < 0.5 else (x, c)) for x in ("s.w", "replace(s.w, 'w', 'N')", "replace(s.w, 'w', 'CAT')")]
    where = [r.choice(conds[t]) for t in r.sample(use + ["s"], r.choice([0, 0, 1, 1, 2, 2]) if len(use) else 1)]
    w = " WHERE " + " AND ".join("(%s)" % c for c in where) if where else ""
    if r.random() < 0.2:  # (rows, sorted by a value from beside the large table)
        q = "SELECT s.id, %s FROM %s%s" % (", ".join(some() for _ in range(r.choice([1, 2]))), frm, w)
        by = [r.choice(["2", some(), num(), "%s * %s" % (some(), some())]) + r.choice(["", " DESC"]) for _ in range(r.choice([1, 1, 2]))]
        return (q, False) if r.random() < 0.2 else (q + " ORDER BY %s, s.id LIMIT %d" % (", ".join(by), r.choice([1, 5, 50, 3000])), True)
    agg = lambda: r.choice(["count(*)", "count(%s)" % some(), "sum(%s)" % num(), "avg(%s)" % num(), "min(%s)" % some(), "max(%s)" % some(), "total(%s)" % num(), "count(DISTINCT %s)" % some(), "sum(%s) FILTER (WHERE %s)" % (num(), r.choice(conds[r.choice(use + ["s"])])),
                            "max(length(%s))" % some(), "sum(%s = %s)" % (some(), some())])
    aggs = [agg() for _ in range(r.choice([1, 2, 3]))]
    if r.random() < 0.08: aggs.append("group_concat(s.id)")
    k = r.random()
    if k < 0.25: return "SELECT %s FROM %s%s" % (", ".join(aggs), frm, w), True
    key = [r.choice(["%s", "%s", "%s", "%s", "upper(%s)", "%s || 'x'", "coalesce(%s, 'none')", "%s IS NULL"]) % some() for _ in range(r.choice([1, 1, 2]))]
    if not subs and r.random() < 0.25:  # (several columns of one row beside it)
        key[0] = r.choice({"d": ["d.cat || d.code", "coalesce(d.cat, d.code, 'zz')", "d.price * 2 + d.id", "CASE WHEN d.price > 20 THEN d.cat ELSE d.code END", "ifnull(d.m, d.e)", "round(d.price)"],
                           "e": ["e.region || e.k", "e.k % 3 + e.id", "coalesce(e.k, -1) > 9"], "f": ["f.name || f.k", "iif(f.e IS NULL, f.name, f.e)", "substr(f.name, 2)"]}[r.choice(use)])
    q = "SELECT %s FROM %s%s GROUP BY %s" % (", ".join(key + aggs), frm, w, ", ".join(key))
    if r.random() < 0.2: q += " HAVING %s" % r.choice(["count(*) > 40", "sum(s.x) > 100", "%s IS NOT NULL" % key[0], "max(s.n) > 90 OR count(*) < 9"])
    if r.random() < 0.12: return "SELECT DISTINCT %s FROM %s%s%s" % (", ".join(key), frm, w, r.choice(["", " ORDER BY 1%s" % (", 2" if len(key) > 1 else "")])), False
    if r.random() < 0.15:  # (a window over the groups, a total beside them)
        return q.replace(" FROM s", ", %s FROM s" % r.choice(["rank() OVER (ORDER BY count(*) DESC, sum(s.n))", "sum(count(*)) OVER ()", "row_number() OVER (PARTITION BY count(*) > 50 ORDER BY sum(s.x), %s)" % ", ".join(key),
                                                             "count(*) * 100.0 / (SELECT count(*) FROM s)", "(SELECT max(price) FROM d)", "lag(count(*)) OVER (ORDER BY %s)" % ", ".join(key), "sum(s.n) / (SELECT 1 + count(*) FROM e WHERE k > 5)"]), 1), False
    if r.random() < 0.5:
        return q + " ORDER BY %s%s LIMIT %d" % (r.choice(["1", "count(*) DESC, 1", "sum(s.n), 1", "max(s.id) DESC, 1"]) + (", 2" if len(key) > 1 else ""), "", r.choice([3, 10, 1000])), len(key) == 1
    return q, False


def as_sets(rows):
    """The rows of a table of more than 4096 may come in any order: a
    group_concat(s.id), and which of 'r1' and 'R1' stands for a NOCASE group."""
    return [[",".join(sorted(v.lower().split(","))) if isinstance(v, str) else v for v in x] for x in rows]


CHANGES = ["UPDATE d SET cat = 'cat' || (id % 5) WHERE id % 7 = 1", "UPDATE s SET d = d + 1 WHERE id % 11 = 2", "DELETE FROM d WHERE id % 13 = 3", "INSERT OR IGNORE INTO d (id, e, cat, price, code) VALUES (3, 1, 'new', 9.5, 'c99')",
           "UPDATE e SET region = 'r9' WHERE id = 2", "DELETE FROM s WHERE id % 101 = 5", "INSERT INTO s (d, f, code, n, x, w) SELECT d, f, code, n, x, w FROM s LIMIT 50", "UPDATE f SET name = 'n1' WHERE k < 5",
           "UPDATE d SET code = 'z' || id WHERE id % 9 = 4", "UPDATE s SET code = 'c1', x = x + 1 WHERE id % 50 = 7", "DELETE FROM e WHERE id = 3",
           "UPDATE d SET id = 900000 WHERE id = 6", "UPDATE d SET cat = 'cat of more than sixteen bytes' || (id % 3) WHERE id % 20 = 9", "UPDATE d SET cat = CAST('c' || id AS BLOB) WHERE id = 10", "UPDATE d SET e = 2.5 WHERE id = 12", "UPDATE f SET e = NULL WHERE k % 4 = 1"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0, help="of the large table (default 5000 to 9000)")
    ap.add_argument("--show", type=int, default=4)
    a = ap.parse_args()
    total = bad = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        load = setup(r, a.rows or r.randrange(5000, 9000))
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load: db.execute(s)
        stmts, open_tx, again = [], False, []
        for _ in range(a.queries):
            k = r.random()
            if k < 0.1:
                stmts.append((r.choice(["ROLLBACK", "ROLLBACK", "COMMIT"]) if open_tx else "BEGIN", None))
                open_tx = not open_tx
            if k < 0.3: stmts.append((r.choice(CHANGES), None))
            q = r.choice(again) if again and r.random() < 0.4 else query(r)  # (the same one after a change)
            again.append(q)
            stmts.append(q)
        want = []
        for s, _ in stmts:
            try: want.append([list(x) for x in db.execute(s)])
            except sqlite3.Error as e: want.append(str(e))
        p = subprocess.run([a.bin, "--json"], input=(";\n".join(load + [s for s, _ in stmts]) + ";\n").encode(), capture_output=True)
        out = p.stdout.decode().splitlines()[len(load):]
        if len(out) != len(stmts) or p.returncode:
            print("round %d: %d answers to %d statements, exit %d: %s" % (i, len(out), len(stmts), p.returncode, p.stderr.decode()[-800:]))
            bad += 1
        for (q, full), line, w in zip(stmts, out, want):
            if full is None: continue
            total += 1
            d = json.loads(line)
            g = d.get("rows")
            if g is None and isinstance(w, str): continue
            if g is not None and not isinstance(w, str):
                g = as_sets(g)
                w = as_sets(w)
                w = [[{"blob": v.hex()} if isinstance(v, bytes) else v for v in x] for x in w]
                if same(g if full else sorted(g, key=lambda x: repr(norm([x]))), w if full else sorted(w, key=lambda x: repr(norm([x])))): continue
            bad += 1
            if bad <= a.show: print("WRONG round %d: %s\n   sqlite3 %s\n   minidb  %s" % (i, q, str(w)[:300], str(g if g is not None else d)[:300]))
    print("%d queries, %d wrong" % (total, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
