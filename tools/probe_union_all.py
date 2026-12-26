#!/usr/bin/env python3
"""Queries on UNION ALL views, subqueries and WITH tables (fold_union.c puts them
into the cores) against sqlite3: totals, conditions, joins, subqueries, ORDER
BY and LIMIT; cores whose columns differ in type, collation and names,
constants, *, groups and views of views among them. Rows are compared in
order where ORDER BY fixes it, else as a set; a LIMIT without an order by
number and by whether the rows are among those without it. Where the types of
the cores' columns differ, conditions name only the columns that are alike:
SQLite puts conditions into the cores, where they compare otherwise (--mixed:
those, too; 2 of 1,000 differ then).

    python3 tools/probe_union_all.py [--bin ./minidb] [--seed 1] [--rounds 40]
"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

TYPES = ["INT", "INTEGER", "TEXT", "REAL", "", "NUMERIC", "TEXT COLLATE NOCASE"]


def val(r):
    return r.choice(["NULL", str(r.randrange(20)), str(r.randrange(20)), "'%d'" % r.randrange(20), "%d.5" % r.randrange(9), "'t%d'" % r.randrange(9), "'T%d'" % r.randrange(9)])


def core(r, t, cols):
    k = r.random()
    if k < 0.35:
        return "SELECT %s FROM %s" % (", ".join(cols), t)
    if k < 0.45 or (ALL != "i" and (k > 0.6 or not MIXED)):
        return "SELECT * FROM %s%s" % (t, " WHERE " + cond(r, "", "g") if k > 0.8 else "")
    if k < 0.6:
        return "SELECT id, %s, %s, g FROM %s WHERE %s" % (r.choice(["k + 1", "k", "-k", "7"]), r.choice(["s", "upper(s)", "'const'", "NULL"]), t, cond(r, "", "kg"))
    if k < 0.7:
        return "SELECT g, count(*), max(s), sum(id) FROM %s GROUP BY g" % t
    if k < 0.78:
        return "SELECT DISTINCT g, k, s, 1 FROM %s" % t
    if k < 0.86:
        return "SELECT x.id, y.k, x.s, y.g FROM %s x JOIN %s y ON y.id = x.g" % (t, r.choice("abc"))
    if k < 0.93:
        return "SELECT %s FROM %s WHERE id < 0" % (", ".join(cols), t)
    return "SELECT %d, %s, %s, %d" % (r.randrange(50), val(r), val(r), r.randrange(9))


ALL = "kksgi"
MIXED = False


def cond(r, p, cols=None):
    cols = cols or ALL
    c = {"i": "id"}.get(c := r.choice(cols), c)
    k = r.random()
    v = val if cols != "i" else (lambda r: str(r.randrange(20)))
    if k < 0.5:
        return "%s%s %s %s" % (p, c, r.choice(["=", "<", ">", "<>", "<=", "IS"]), v(r))
    if k < 0.6:
        return "%s%s IN (%s, %s, %s)" % (p, c, v(r), v(r), v(r))
    if k < 0.7:
        return "%s%s %% %d = 1" % (p, c, r.choice([2, 3]))
    if k < 0.78:
        return "%s%s LIKE '%%%s%%'" % (p, c, r.choice("t1T5"))
    if k < 0.86:
        return "length(%s%s) = %d" % (p, c, r.randrange(1, 4))
    if k < 0.93:
        return "%s%s IS NOT NULL" % (p, c)
    return "(%s OR %s)" % (cond(r, p, cols), cond(r, p, cols))


def agg(r, p):
    return r.choice(["count(*)", "count(*)", "sum(%sk)", "sum(%sid)", "avg(%sid)", "total(%sid)", "min(%ss)", "max(%sk)", "count(%ss)", "max(%ss) || '!'", "sum(%sid) + count(*)", "count(DISTINCT %sg)", "sum(%sk * 2)",
                     "min(%sg)", "coalesce(sum(%sid), 0)"]).replace("%s", p)


def query(r):
    v = r.choice(["v", "v", "v", "w"])
    src = r.choice(["%s", "%s x", "(SELECT * FROM %s) x", "(SELECT id, k, s, g FROM a UNION ALL SELECT id, k, s, g FROM b) x"])
    p = "x." if src.endswith("x") else ""
    frm = src.replace("%s", v)
    w = " WHERE " + " AND ".join(cond(r, p) for _ in range(r.choice([1, 1, 2]))) if r.random() < 0.7 else ""
    k = r.random()
    if k < 0.3:
        return "SELECT %s FROM %s%s" % (", ".join(agg(r, p) for _ in range(r.choice([1, 2, 3]))), frm, w), None
    if k < 0.5:
        cols = r.choice(["*", "%sid, %sk", "%sk, %ss, %sg, %sid", "%sk AS z, %sid", "%sid, %sk || '-' AS s", "typeof(%sk), %ss"]).replace("%s", p)
        return "SELECT %s FROM %s%s" % (cols, frm, w), None
    if k < 0.65:
        cols, by = r.choice([("*", "1, 2, 3, 4"), ("%sk, %ss, %sg, %sid", "%sk, %ss, %sg, %sid"), ("%sk AS z, %ss, %sid, %sg", "z DESC, 2, %sid, 4"), ("%sid, %sk, %sg, upper(%ss) AS s", "s, %sid DESC, %sk, 3"),
                             ("%sk, %sg, %ss, %sid", "%ss COLLATE NOCASE DESC, %ss, %sid, %sk, %sg"),
                             ("%sid AS i", "%sg, %sid, %sk, %ss"), ("%sid AS i, %sk || '.' AS q", "%sid % 3, i DESC, %sk, %ss, %sg"), ("*, %sid + 1 AS n", "%sg % 2, n, %sk, %ss, %sg"), ("%ss", "length(%ss), %ss")])
        lim = r.choice(["", " LIMIT 5", " LIMIT 3 OFFSET 4", " LIMIT 1"])
        return "SELECT %s FROM %s%s ORDER BY %s%s" % (cols.replace("%s", p), frm, w, by.replace("%s", p), lim), "order"
    if k < 0.75:
        return "SELECT %sid, %sk, %ss FROM %s%s LIMIT %d" % (p, p, p, frm, w, r.choice([1, 3, 10])), "limit"
    if k < 0.87:
        t = r.choice(["a", "b", "c", "w"])
        on = r.choice(["y.id = %sk", "y.g = %sg AND y.id < 5", "y.k = %sk"]).replace("%s", p or v + ".")
        tail = " AND %sid < 12" % (p or v + ".")
        q = r.choice(["count(*)", "count(*), sum(%sid), max(y.id)", "%sid, y.id, y.s", "%sk, y.*"]).replace("%s", p or v + ".")
        return "SELECT %s FROM %s" % (q, r.choice(["%s JOIN %s y ON %s%s", "%s LEFT JOIN %s y ON %s%s"]) % (frm, t, on, tail) if r.random() < 0.7 else "%s y JOIN %s ON %s%s" % (t, frm, on, tail)), None
    if k < 0.94:
        inner = r.choice(["(SELECT count(*) FROM v WHERE v.g = o.g)", "(SELECT max(v.id) FROM v WHERE v.k = o.k)", "EXISTS (SELECT 1 FROM v WHERE v.id = o.k)", "o.k IN (SELECT k FROM v WHERE v.g = 1)",
                          "(SELECT v.id FROM v WHERE v.k = o.k ORDER BY v.id LIMIT 1)", "(SELECT sum(v.id) FROM v JOIN b ON b.id = v.g WHERE b.g = o.g)"])
        return "SELECT o.id, %s FROM a o" % inner, None
    return "WITH q(i, j) AS (SELECT id, k FROM a UNION ALL SELECT g, k FROM c) SELECT %s FROM q%s" % (
        r.choice(["count(*), max(j)", "i, j", "sum(i)", "(SELECT count(*) FROM q z WHERE z.i = q.i), i"]), r.choice(["", " WHERE j > 5", " WHERE i IN (SELECT j FROM q)"])), None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=40)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    ap.add_argument("--show", type=int, default=5)
    ap.add_argument("--mixed", action="store_true")
    a = ap.parse_args()
    n = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        setup = []
        global ALL, MIXED
        MIXED = a.mixed
        alike = r.random() < 0.6
        ALL = "kksgi" if alike or a.mixed else "i"
        types = [r.choice(TYPES), r.choice(TYPES)]
        for t in "abc":
            k, s = types if alike else [r.choice(TYPES), r.choice(TYPES)]
            setup.append("CREATE TABLE %s (id INTEGER PRIMARY KEY, k %s, s %s, g INT)" % (t, k, s))
            rows = a.rows or r.choice([0, 3, 30, 30, 300])
            if rows:
                setup.append("INSERT INTO %s VALUES %s" % (t, ", ".join("(%d, %s, %s, %d)" % (i + 1, val(r), val(r), r.randrange(9)) for i in range(rows))))
            if r.random() < 0.3:
                setup.append("CREATE INDEX %s_k ON %s (k)" % (t, t))
        cols = ["id", "k", "s", "g"]
        for v in "vw":
            cs = ["SELECT id, k, s, g FROM a" if r.random() < 0.7 else "SELECT id AS id, k AS k, s AS s, g AS g FROM a WHERE g < 7"] + [core(r, r.choice("abc"), cols) for _ in range(r.choice([1, 1, 2, 4]))]
            if v == "w" and r.random() < 0.3:
                cs.append("SELECT * FROM v")
            setup.append("CREATE VIEW %s%s AS %s" % (v, r.choice(["", "", " (id, k, s, g)"]), " UNION ALL ".join(cs)))
        qs = [query(r) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(setup + [q for q, _ in qs]) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(setup) + len(qs):
            print("seed %d: %d answers for %d statements" % (seed, len(out), len(setup) + len(qs)))
            bad += 1
            continue
        db = sqlite3.connect(":memory:")
        for s in setup:
            db.execute(s)
        for (q, how), line in zip(qs, out[len(setup):]):
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            n += 1
            rows = got.get("rows")
            if rows is None or isinstance(want, str):
                ok = rows is None and isinstance(want, str)
            elif how == "order":
                ok = rows == want
            elif how == "limit":
                rest = [list(x) for x in db.execute(q[: q.rindex(" LIMIT")])]
                ok = len(rows) == len(want) and all(x in rest for x in rows)
            else:
                ok = sorted(map(repr, rows)) == sorted(map(repr, want))
            if not ok:
                bad += 1
                if bad <= a.show:
                    print("seed %d: %s\n   %s\n   got  %s\n   want %s" % (seed, q, "; ".join(s for s in setup if s[0] == "C"), str(got.get("rows", got))[:300], str(want)[:300]))
    print("%d queries, %d differ" % (n, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
