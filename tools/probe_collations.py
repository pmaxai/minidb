#!/usr/bin/env python3
"""Random queries over tables whose text columns have collations of their own
(BINARY, NOCASE, RTRIM), against sqlite3: columns of two collations compared in
joins, IN (SELECT …), EXISTS, scalar subqueries, groups and set operations. Which
collation a comparison uses depends on its left side; a way that finds equal
values by an index, a hash table or groups of the other column must use it, too.

    python3 tools/probe_collations.py [--bin ./minidb] [--seed 1] [--rounds 30]
"""
import argparse
import json
import random
import sqlite3
import subprocess

COLLS = ["", "", " COLLATE NOCASE", " COLLATE RTRIM"]
FORMS = ["key%d", "Key%d", "KEY%d", "key%d ", "Key%d  ", "key%d "]


def text(r, few):
    k = r.random()
    if k < 0.06:
        return "NULL"
    return "'" + r.choice(FORMS) % r.randrange(few) + "'"


def table(r, name, rows, few):
    cols = ["p", "q", "n"]
    decl = ["p TEXT" + r.choice(COLLS), "q TEXT" + r.choice(COLLS), "n INT"]
    out = ["CREATE TABLE %s (id INTEGER PRIMARY KEY, %s)" % (name, ", ".join(decl))]
    for i in range(0, rows, 1000):
        out.append("INSERT INTO %s VALUES %s" % (name, ", ".join("(%d, %s, %s, %d)" % (j + 1, text(r, few), text(r, few), r.randrange(9)) for j in range(i, min(rows, i + 1000)))))
    for c in cols:
        if r.random() < 0.3:
            out.append("CREATE INDEX %s_%s ON %s (%s%s%s)" % (name, c, name, c, r.choice(COLLS) if c != "n" else "", r.choice(["", ", n", ", id"]) if c != "n" else ""))
    return out


def side(r, a):
    c = "%s.%s" % (a, r.choice("pq"))
    k = r.random()
    return c if k < 0.8 else c + r.choice(COLLS) if k < 0.92 else "+" + c if k < 0.96 else "lower(%s)" % c


def equal(r, a, b):
    x, y = side(r, a), side(r, b)
    return "%s = %s" % ((x, y) if r.random() < 0.5 else (y, x))


def own(r, a, few):
    return r.choice(["%s.n < %d" % (a, r.randrange(9)), "%s.n = %d" % (a, r.randrange(9)), "%s = %s" % (side(r, a), text(r, few)),
                     "%s IN (%s, %s, %s)" % (side(r, a), text(r, few), text(r, few), text(r, few)), "%s > %s" % (side(r, a), text(r, few)), "%s.id %% 3 = 1" % a])


def also(r, a, few):
    return " AND " + own(r, a, few) if r.random() < 0.6 else ""


def agg(r, a):
    return r.choice(["count(*)", "min(%s.id)" % a, "max(%s.id)" % a, "sum(%s.n)" % a, "count(DISTINCT %s.n) || ' ' || min(%s.id)" % (a, a), "count(DISTINCT %s.%s)" % (a, r.choice("pq")),
                     "count(*) + min(%s.id)" % a])


def through(r, t):
    """The table itself, or a query, a view on it that gives its columns, some as expressions."""
    k = r.random()
    if k < 0.75: return t
    if k < 0.85: return "v_" + t
    p, q = ("+p", "q") if r.random() < 0.4 else ("p", r.choice(["q", "q COLLATE NOCASE", "q || ''", "lower(q)"])) if r.random() < 0.6 else ("q", "p")
    return "(SELECT id, %s AS p, %s AS q, n FROM %s%s)" % (p, q, t, r.choice(["", "", " WHERE n < 7", " LIMIT 90000", " UNION ALL SELECT id, p, q, n FROM %s WHERE n = 3" % t]))


def value(r, few):
    """Comparisons whose collation comes from an argument."""
    x, y, z = side(r, "x"), side(r, "x"), text(r, few)
    return r.choice(["CASE %s WHEN %s THEN 1 WHEN %s THEN 2 ELSE 3 END" % (x, z, y), "%s BETWEEN %s AND %s" % (x, z, y), "%s BETWEEN %s AND %s" % (z, x, y), "nullif(%s, %s)" % (x, y), "min(%s, %s)" % (x, y), "max(%s, %s, %s)" % (x, z, y),
                     "%s IS %s" % (x, y), "%s IN (%s, %s)" % (z, x, y), "(%s, x.n) = (%s, x.n)" % (x, y), "(%s, x.n) < (%s, 5)" % (x, z), "%s IS NOT DISTINCT FROM %s" % (z, x), "(%s < %s) + 0" % (x, y), "iif(%s = %s, 1, 0)" % (z, x)])


def query(r, few):
    a, b, c = [through(r, t) for t in r.sample(["t", "u", "s"], 3)]
    k = r.randrange(12)
    if k == 9:
        return "SELECT x.id, %s, %s FROM %s x WHERE %s" % (value(r, few), value(r, few), a, own(r, "x", few))
    if k == 10:
        g = side(r, "x")
        return "SELECT x.id, %s FROM %s x WHERE %s" % (r.choice(["count(*) OVER (PARTITION BY %s)" % g, "rank() OVER (ORDER BY %s)" % g, "dense_rank() OVER (PARTITION BY x.n ORDER BY %s DESC)" % g, "min(x.id) OVER (PARTITION BY %s, x.n)" % g,
                                                                "sum(x.n) OVER (ORDER BY %s)" % g]), a, own(r, "x", few))
    if k == 11:
        return "SELECT count(*), sum(x.id) FROM %s x WHERE %s OR %s" % (a, value(r, few), own(r, "x", few))
    if k == 0:
        return "SELECT x.id, (SELECT %s FROM %s y WHERE %s%s) FROM %s x" % (agg(r, "y"), b, equal(r, "x", "y"), also(r, "y", few), a)
    if k == 1:
        return "SELECT count(*), sum(x.id) FROM %s x WHERE %sEXISTS (SELECT 1 FROM %s y WHERE %s%s)" % (a, r.choice(["", "NOT "]), b, equal(r, "x", "y"), also(r, "y", few))
    if k == 2:
        return "SELECT count(*), sum(x.id) FROM %s x WHERE %s %sIN (SELECT %s FROM %s y%s)" % (a, side(r, "x"), r.choice(["", "NOT "]), side(r, "y"), b, " WHERE y.q IS NOT NULL AND y.p IS NOT NULL" + also(r, "y", few))
    if k == 3:
        return "SELECT count(*), sum(x.id), sum(y.id) FROM %s x %sJOIN %s y ON %s%s WHERE %s" % (a, r.choice(["", "LEFT "]), b, equal(r, "x", "y"), also(r, "y", few), own(r, "x", few))
    if k == 4:
        return "SELECT count(*), sum(x.id), sum(z.id) FROM %s x JOIN %s y ON %s JOIN %s z ON %s WHERE %s AND %s" % (a, b, equal(r, "x", "y"), c, equal(r, "y", "z"), own(r, "x", few), own(r, "z", few))
    if k == 5:
        return "SELECT x.id, (SELECT %s FROM %s y JOIN %s z ON z.id = y.n WHERE %s%s) FROM %s x WHERE x.id < 60" % (agg(r, "y"), b, c, equal(r, "x", "y"), also(r, "y", few), a)
    if k == 6:
        g = side(r, "x")
        return "SELECT count(*), sum(n), sum(m) FROM (SELECT count(*) AS n, min(x.id) AS m FROM %s x WHERE %s GROUP BY %s%s)" % (a, own(r, "x", few), g, r.choice(["", ", " + side(r, "x"), ", x.n"]))
    if k == 7:
        return "SELECT count(*) FROM (SELECT %s FROM %s x %s SELECT %s FROM %s y WHERE %s)" % (side(r, "x"), a, r.choice(["UNION", "EXCEPT", "INTERSECT"]), side(r, "y"), b, own(r, "y", few))
    return "SELECT x.id, (SELECT y.id FROM %s y WHERE %s%s ORDER BY y.n%s, y.id LIMIT 1) FROM %s x" % (b, equal(r, "x", "y"), also(r, "y", few), r.choice(["", " DESC"]), a)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=30)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    n = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        few = r.choice([5, 40, 300])
        setup = []
        sizes = [12, 30, 20000] if few == 300 and r.random() < 0.6 else [r.choice([12, 100, 1000, 3000]) for _ in range(3)]
        r.shuffle(sizes)
        for name, rows in zip("tus", sizes):
            setup += table(r, name, a.rows or rows, few)
            setup.append("CREATE VIEW v_%s AS SELECT id, %s FROM %s" % (name, r.choice(["p, q, n", "q AS p, p AS q, n", "+p AS p, q, n", "p, q COLLATE RTRIM AS q, n", "lower(p) AS p, q || '' AS q, n"]), name))
        qs = [query(r, few) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(setup + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        db = sqlite3.connect(":memory:")
        for s in setup:
            db.execute(s)
        if len(out) != len(setup) + len(qs):
            print("seed %d: %d answers for %d statements" % (seed, len(out), len(setup) + len(qs)))
            bad += 1
            continue
        for q, line in zip(qs, out[len(setup):]):
            got, want = json.loads(line), [list(x) for x in db.execute(q)]
            n += 1
            if sorted(map(repr, got.get("rows", []))) != sorted(map(repr, want)):
                bad += 1
                if bad <= 5:
                    print("seed %d: %s\n   %s\n   got  %s\n   want %s" % (seed, q, "; ".join(s for s in setup if s[0] == "C"), str(got.get("rows", got))[:300], str(want)[:300]))
    print("%d queries, %d differ" % (n, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
