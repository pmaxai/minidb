#!/usr/bin/env python3
"""Which row min() and max() take the other columns from, SELECT max(d), id FROM t, where several have
that value: SQLite plans such a query as one with ORDER BY d (endrow.c). Small tables with ties and values that
are equal but not the same (1 and 1.0), all kinds of indexes, conditions, joins of two tables, HAVING,
min and max alone, in subqueries; and the rows that groups take them from, with ORDER BY in any
direction over one table or two, where indexes are walked backwards; and which of equal rows come first
with ORDER BY … LIMIT, or stand for the others with DISTINCT, by numbers and names, COLLATE and NULLS
LAST; the first row of subqueries; lists of values. Every answer against sqlite3; rows without any
value are left out.

  tools/probe_end_rows.py [--bin B] [--seed S] [--rounds N] [--big]"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

BIG = "--big" in sys.argv  # (tables of up to 2,500 rows, each query three times: indexes of our own are made for them)
if BIG: sys.argv.remove("--big")
OPT = options(60)
INDEXES = ["d", "d DESC", "d, b", "d DESC, b DESC", "d, b DESC", "d DESC, b", "b", "b, d", "b DESC, d", "k", "k, d", "d, k DESC"]


def table(r, t):
    kind = r.choice(["", "", "INT", "REAL", "TEXT", "TEXT COLLATE NOCASE"])
    d = {"INT": ["1", "2", "3", "NULL"], "REAL": ["1.5", "2", "3", "NULL"]}.get(kind, ["'a'", "'b'", "'c'", "NULL", "'x'"] if "TEXT" in kind else ["1", "1.0", "2", "2.0", "NULL", "0", "'a'", "-1", "-1.0"])
    if "NOCASE" in kind: d += ["'A'", "'B'", "'X'"]
    if r.random() < 0.08: d = ["NULL"]
    rows = r.choice([4, 20, 60]) if not BIG else r.choice([300, 900, 2500])
    out = ["CREATE TABLE %s(id INTEGER PRIMARY KEY, d %s, b, k INT)" % (t, kind), "INSERT INTO %s(d, b, k) VALUES %s" % (t, ", ".join("(%s, %s, %d)" % (r.choice(d), r.choice(["1", "2", "3", "'x'"]), r.randrange(12 if not BIG else 300)) for _ in range(rows)))]
    out += ["CREATE INDEX %s%d ON %s(%s)" % (t, i, t, x) for i, x in enumerate(r.sample(INDEXES, r.choice([0, 1, 1, 2, 3])))]
    if r.random() < 0.3: out.append("DELETE FROM %s WHERE id %% 5 = 2" % t)
    return out


def grouped(r):
    desc = lambda: r.choice(["", "", " DESC"])
    if r.random() < 0.35:
        g = r.choice(["t.k", "u.k", "t.b", "u.id", "t.d", "t.b, t.k", "t.k, u.b", "u.b, t.id"])
        frm = r.choice(["t JOIN u ON u.k = t.k", "t JOIN u ON u.id = t.k", "t LEFT JOIN u ON u.k = t.id", "t, u"])
        x, ids, w = r.choice(["t.d", "u.d", "u.b", "t.k"]), "t.id, u.id", r.choice(["", "", " WHERE t.b = 2", " WHERE u.k > 3", " WHERE t.k = 4"])
    else:
        g = r.choice(["k", "b", "d", "k, b", "b, d", "d, k", "k % 3"])
        frm, x, ids, w = "t", r.choice(["d", "b", "id % 3", "k"]), "id", r.choice(["", "", " WHERE d > 1", " WHERE id > 2", " WHERE k < 9", " WHERE b = 2", " WHERE k = 3", " WHERE k IN (1, 2, 3)", " WHERE b IN (1, 3) AND id > 3"])
    n = len(g.split(", "))
    aggs = r.choice(["%s(%s)" % (r.choice(["min", "max"]), x)] * 4 + ["count(*)", "max(%s), min(%s)" % (x, x), "group_concat(%s)" % ids.split(", ")[-1], "sum(%s)" % ids.split(", ")[0]])
    order = r.choice(["", " ORDER BY " + ", ".join(e + desc() for e in g.split(", ")), " ORDER BY " + ", ".join(str(i + 1) + desc() for i in range(n)), " ORDER BY %d%s, %s" % (n + 1, desc(), ", ".join(str(i + 1) for i in range(n)))])
    return "SELECT %s, %s, %s FROM %s%s GROUP BY %s%s%s%s" % (g, aggs, ids, frm, w, g, r.choice(["", "", "", " HAVING count(*) > 1"]), order, r.choice(["", "", " LIMIT 3"]))


def ordered(r):
    desc = lambda: r.choice(["", " DESC"])
    if r.random() < 0.3:
        cols = r.sample(["d", "b", "k"], r.choice([1, 2, 2, 3]))
        coll, ends = r.choice(["", "", " COLLATE BINARY", " COLLATE NOCASE"]), r.choice([[""], ["", " DESC"], ["", " DESC", " NULLS LAST", " DESC NULLS FIRST"]])
        by = r.choice([list(range(len(cols))), list(range(len(cols))), r.sample(range(len(cols)), r.randint(1, len(cols)))])
        w = r.choice(["", " WHERE d > 1", " WHERE id < 12", " WHERE k > 3", " WHERE b = 2"])
        return "SELECT %s%s FROM t%s ORDER BY %s%s" % (r.choice(["DISTINCT ", "DISTINCT ", ""]), ", ".join(cols), w, ", ".join(r.choice([str(i + 1), cols[i]]) + coll + r.choice(ends) for i in by), r.choice(["", "", " LIMIT 3"]))
    if r.random() < 0.4:
        by = r.sample(["d", "b", "k", "id"], r.choice([1, 1, 2]))
        w = r.choice(["", " WHERE d > 1", " WHERE id > 2", " WHERE k < 9", " WHERE b = 2", " WHERE k = 3 AND d > 1", " WHERE b > 1 AND k > 2", " WHERE k IN (1, 2, 5)", " WHERE d = 1 OR d = 3"])
        return "SELECT id, d, b FROM t%s ORDER BY %s%s" % (w, ", ".join(x + desc() for x in by), r.choice(["", " LIMIT 5", " LIMIT 3 OFFSET 2"]))
    frm = r.choice(["t JOIN u ON u.k = t.k", "t JOIN u ON u.id = t.k", "t LEFT JOIN u ON u.k = t.id", "t, u", "t JOIN u ON u.b = t.b AND u.k > t.k"])
    by = r.sample(["t.d", "u.d", "t.b", "u.b", "t.k", "u.k", "t.id", "u.id"], r.choice([1, 1, 2]))
    w = r.choice(["", " WHERE t.b = 2", " WHERE u.k > 3", " WHERE t.d > 1", " WHERE t.d BETWEEN 1 AND 2"])
    return "SELECT t.id, u.id, %s FROM %s%s ORDER BY %s%s" % (by[0], frm, w, ", ".join(x + desc() for x in by), r.choice(["", " LIMIT 5", " LIMIT 5", " LIMIT 2 OFFSET 2"]))


def nested(r):
    col, form = r.choice(["d", "b", "k", "id"]), r.choice(["scalar", "scalar", "derived", "in", "counted"])
    w = r.choice(["", " WHERE k > 3", " WHERE d > 1", " WHERE id < 12", " WHERE b = 2"] + [" WHERE k > x.k", " WHERE id < x.id", " WHERE b = x.b", " WHERE d = x.d"] * (form == "scalar"))
    o = r.choice(["", "", " ORDER BY %s%s" % (r.choice(["d", "b", "k", "1"]), r.choice(["", " DESC"]))])
    sub = "SELECT %s%s FROM u%s%s%s" % (r.choice(["DISTINCT ", "", ""]), col, w, o, r.choice(["", " LIMIT 1", " LIMIT 3", " LIMIT 1 OFFSET 1"]))
    if form == "scalar": return "SELECT x.id, (%s) FROM t x WHERE x.id < 6" % sub
    if form == "derived": return "SELECT * FROM (%s) LIMIT 5" % sub
    if form == "in": return "SELECT id FROM t WHERE %s IN (%s) ORDER BY id" % (col, sub)
    return "SELECT count(*), group_concat(%s) FROM (%s)" % (col, sub)


def query(r):
    k = r.random()
    if k < 0.35: return grouped(r)
    if k < 0.55: return ordered(r)
    if k < 0.7: return nested(r)
    f = r.choice(["min", "max"])
    if r.random() < 0.35:
        x = r.choice(["t.d", "u.d", "t.b", "u.d || ''"])
        frm = r.choice(["t JOIN u ON u.k = t.k", "t JOIN u ON u.id = t.k", "t LEFT JOIN u ON u.k = t.id", "t, u", "t JOIN u ON u.b = t.b AND u.k < t.k"])
        w = r.choice(["", "", "t.b = 2", "u.d > 1", "t.id > 2 AND u.b <> 3", "t.k BETWEEN 1 AND 6"])
        return "SELECT %s(%s), t.id, u.id FROM %s%s" % (f, x, frm, " WHERE " + w if w else "")
    x = r.choice(["d", "d", "d", "b", "d + 0", "k"])
    w = r.choice(["", "", "", "k IN (1, 2, 3)", "d IN (1, 3) AND id > 3", "b = 1 OR b = 3", "d IN (SELECT 1 UNION ALL SELECT 2)", "b <> 1", "b = 2", "id > 2", "d > 0", "d < 2", "b > 1", "id > 3 AND b < 3", "b + 0 IN (1, 2)", "k BETWEEN 2 AND 8", "b = 1 OR k = 3", "d IS NOT NULL"])
    where = " WHERE " + w if w else ""
    k = r.random()
    if k < 0.2: return "SELECT %s(%s) FROM t%s" % (f, x, where)
    if k < 0.3: return "SELECT %s(%s) AS m, id FROM t%s HAVING m IS NOT NULL" % (f, x, where)
    if k < 0.4: return "SELECT m, i FROM (SELECT %s(%s) AS m, id AS i FROM t%s)" % (f, x, where)
    return "SELECT %s(%s), %s FROM t%s" % (f, x, r.choice(["id", "id, b", "b, k, id", "id + 1, d"]), where)


def main():
    asked = bad = 0
    for n in range(OPT.rounds):
        r = random.Random(OPT.seed * 1000 + n)
        load = table(r, "t") + table(r, "u")
        lite = sqlite3.connect(":memory:")
        for s in load: lite.execute(s)
        qs = [query(r) for _ in range(40)]
        if BIG: qs = [q for q in qs if "t, u" not in q and "u.b = t.b" not in q] * 3
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            want = [list(x) for x in lite.execute(q)]
            if not want: continue
            if want[0][0] is None and " GROUP " not in q and (" IN (" in q or " OR " in q): continue # (no value for any of a list: the first row of the last one, in sqlite3)
            asked += 1
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            if repr(got.get("rows")) == repr(want): continue
            bad += 1
            if bad <= 6: print("seed %d round %d: %s\n  %s\n  minidb %s\n  sqlite %s" % (OPT.seed, n, q, "; ".join(x for x in load if "INDEX" in x or "CREATE" in x), got.get("rows", got), want))
    print("%d queries, %d differ" % (asked, bad))
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
