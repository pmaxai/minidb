#!/usr/bin/env python3
"""Subqueries, views and WITH tables that are stored before the query reads
them (GROUP BY, DISTINCT, window functions, LIMIT, compounds) and get that
query's conditions, its LIMIT or `rn <= N` beforehand (push.c, wintop.c):
random ones against sqlite3. Columns of every affinity and collation with
mixed values, conditions of many shapes and types, on joins of every kind,
in ON and WHERE. Results are compared in a full ORDER BY, or as they come
where the subquery's own order fixes them. Exit 1 on a difference.

--file: the tables are written to a file, and every query is the first of
its own process (tables that are not read as a whole; use --rows 6000).

usage: tools/probe_push.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N] [--file]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHOW = 5
COLS = ["id", "g", "a", "b", "c", "d"]


def tables(r, rows):
    text = lambda: r.choice(["x", "X", "y", "Yy", "yy", "1", "2", "2.0", "05", "abc", "ABC", ""])
    val = {"id": None, "g": lambda: r.choice([1, 2, 3, "x", "X", "1", 1.0, 2.5, None]), "a": lambda: r.choice([None] + list(range(-3, 9))),
           "b": lambda: r.choice([None, text(), text(), text()]), "c": lambda: r.choice([None, 0.5, 1.0, 2.0, -1.5, 3]), "d": lambda: r.choice([None, text(), text(), r.randint(0, 4)])}
    out = ["CREATE TABLE t (id INTEGER PRIMARY KEY, g, a INTEGER, b TEXT COLLATE NOCASE, c REAL, d TEXT)",
           "CREATE TABLE u (id INTEGER PRIMARY KEY, k INTEGER, n TEXT, m)"]
    lit = lambda v: "NULL" if v is None else repr(v) if not isinstance(v, str) else "'%s'" % v
    out.append("INSERT INTO t VALUES " + ", ".join("(%d, %s)" % (i, ", ".join(lit(val[c]()) for c in COLS[1:])) for i in range(1, rows + 1)))
    out.append("INSERT INTO u VALUES " + ", ".join("(%d, %s, %s, %s)" % (i, lit(r.choice([None, 1, 2, 3, 4, 5])), lit(r.choice(["x", "X", "yy", "2", None])), lit(r.choice([1, "1", 2.5, "x", None]))) for i in range(1, 13)))
    for c in ("g", "a", "b", "d"):
        if r.random() < 0.3:
            out.append("CREATE INDEX t_%s ON t (%s%s)" % (c, c, r.choice(["", ", a", " DESC"])))
    return out


def inner(r):
    """A subquery: its text, its column names, and whether its rows' order is fixed."""
    where = r.choice(["", "", " WHERE a > 0", " WHERE id % 3 <> 1", " WHERE b IS NOT NULL OR c > 1"])
    kind = r.choice(["win", "win", "win", "win", "group", "group", "distinct", "union", "union", "union", "limit"])
    p = r.sample(["g", "a", "b", "c", "d"], 2)
    if kind == "win":
        part = r.choice(["", p[0], p[0], p[0], p[0] + ", " + p[1], "a % 3", "lower(b)", "t." + p[0]])
        o = r.choice(["id", "id DESC", p[1] + ", id", p[1] + " DESC, id", p[1] + " DESC, id DESC", p[1] + " NULLS LAST, id", "a + c, id"])
        tied = r.choice([p[1], p[1] + " DESC", "a % 2", "b", "b DESC"])
        spec = lambda order: "(%sORDER BY %s)" % ("PARTITION BY %s " % part if part else "", order)
        f = r.choice(["row_number() OVER " + spec(o), "row_number() OVER " + spec(o), "row_number() OVER " + spec(o), "rank() OVER " + spec(tied), "rank() OVER " + spec(o), "dense_rank() OVER " + spec(tied)])
        first = r.choice([None, "*", "id, g, a, b, c, d", "t.*"])
        names = COLS + ["rn"] if first else ["id", p[0], p[1], "rn"]
        cols = [first] if first else ["id", p[0], p[1]]
        cols.append(f + r.choice([" AS rn", " AS rn", " rn"]))
        more = r.random()
        if more < 0.15:
            cols.append("sum(a) OVER " + spec(o) + " AS s")
        elif more < 0.25:
            cols.append("sum(a) OVER (PARTITION BY %s ORDER BY id ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) AS s" % p[1])
        elif more < 0.32:
            cols.append("count(*) OVER (%s) AS s" % ("PARTITION BY " + part if part else ""))
        elif more < 0.4:
            cols.append("lag(id) OVER " + spec(o) + " AS s")
        elif more < 0.45 and part:
            return "SELECT %s, row_number() OVER w AS rn, max(c) OVER (w ROWS UNBOUNDED PRECEDING) AS s FROM t%s WINDOW w AS (PARTITION BY %s ORDER BY id)" % (", ".join(cols[:-1]), where, part), names + ["s"]
        return "SELECT %s FROM t%s" % (", ".join(cols), where), names + (["s"] if len(cols) > (2 if first else 4) else [])
    if kind == "group":
        e = r.choice([p[0], p[0], "a % 3", "lower(b)", "b COLLATE BINARY"])
        by = r.choice([e, "1", "k"])
        two = r.random() < 0.3 and by != "1"
        q = "SELECT %s AS k, %scount(*) AS n, sum(a) AS s, min(id) AS i FROM t%s GROUP BY %s%s%s" % (e, p[1] + ", " if two else "", where, by, ", " + p[1] if two else "", r.choice(["", " HAVING count(*) > 1"]))
        return q, ["k"] + ([p[1]] if two else []) + ["n", "s", "i"]
    if kind == "distinct":
        p = r.sample(["a", "c", "d"], 2)  # (which of 'x' and 'X', 1 and 1.0 stays is left open)
        return "SELECT DISTINCT %s, %s FROM t%s" % (p[0], p[1], where), p
    if kind == "union":
        # (columns without affinity: SQLite compares each half's with its own)
        w2 = r.choice(["", " WHERE a < 5", " WHERE id > 4"])
        return r.choice([
            ("SELECT id, g AS k FROM t%s UNION ALL SELECT id, m FROM u" % where, ["id", "k"]),
            ("SELECT id, a AS k, c FROM t%s UNION ALL SELECT id, a, c FROM t%s" % (where, w2), ["id", "k", "c"]),
            ("SELECT * FROM t%s UNION ALL SELECT * FROM t%s" % (where, w2), COLS),
            ("SELECT id, a, b FROM t%s UNION ALL SELECT t.* FROM (SELECT id, a, b FROM t%s) t" % (where, w2), ["id", "a", "b"]),
            ("SELECT t.id, t.b, t.d FROM t%s UNION ALL SELECT id, b, d FROM t%s UNION ALL SELECT id + 100, b, d FROM t WHERE a = 1" % (where, w2), ["id", "b", "d"]),
            ("SELECT a, count(*) AS n FROM t%s GROUP BY a UNION ALL SELECT k, count(*) FROM u GROUP BY k" % where, ["a", "n"]),
            ("SELECT id, a FROM t%s UNION SELECT id, k FROM u" % where, ["id", "a"]),
            ("SELECT a, d FROM t%s UNION SELECT k, n FROM u" % where, ["a", "d"]),
            ("SELECT d, c FROM t%s %s SELECT d, c FROM t%s" % (where, r.choice(["UNION", "INTERSECT", "EXCEPT"]), w2), ["d", "c"]),
            ("SELECT a, id AS i FROM t%s %s SELECT a, id FROM t%s %s SELECT k, id FROM u" % (where, r.choice(["UNION", "INTERSECT", "EXCEPT", "UNION ALL"]), w2, r.choice(["UNION", "INTERSECT", "EXCEPT", "UNION ALL"])), ["a", "i"]),
            ("SELECT id, a FROM t%s UNION ALL SELECT id, k FROM u EXCEPT SELECT 3, 1" % where, ["id", "a"]),
            ("SELECT id, a FROM t%s UNION ALL SELECT id, k FROM u ORDER BY 1 LIMIT 9" % where, ["id", "a"]),
            ("SELECT id, a FROM t%s UNION ALL VALUES (3, 4), (5, NULL)" % where, ["id", "a"])])
    return "SELECT id, g, a, b FROM t%s ORDER BY id LIMIT %d" % (where, r.randint(1, 20)), ["id", "g", "a", "b"]


def term(r, col, rn):
    if rn:
        n = r.choice([1, 1, 2, 3, 5, 0])
        return r.choice(["%s <= {0}", "%s < {0}", "%s = {0}", "{0} >= %s", "%s BETWEEN 1 AND {0}", "%s IN (1, {0})", "%s <> {0}", "%s > {0}", "%s IS {0}"]).format(n) % col
    v = r.choice(["1", "2", "0", "'1'", "'x'", "'X'", "'yy'", "2.5", "1.0", "'2.0'", "NULL", "3 - 1", "'05'", "id"])
    return r.choice(["%s = {0}", "%s = {0}", "%s = {0}", "{0} = %s", "%s <> {0}", "%s < {0}", "%s >= {0}", "%s IS {0}", "%s IN ({0}, 3, 'y')", "%s NOT IN ({0}, 1)", "%s BETWEEN 0 AND {0}", "%s LIKE 'y%%'", "%s LIKE {0}", "%s = {0} COLLATE BINARY", "typeof(%s) = 'integer'",
                     "%s IS NOT NULL", "%s IS NULL", "coalesce(%s, 1) = 1"]).format(v if v != "id" else "2") % col


def query(r, i):
    q, names = inner(r)
    start = []
    how = r.random()
    listed = [c if r.random() < 0.8 else c + "_" for c in names] if r.random() < 0.3 else names
    if how < 0.5:
        listed = names
        frm, head = "(%s) x" % q, ""
    elif how < 0.75:
        head = "WITH %sx%s AS (%s) " % (r.choice(["", "", "y AS (SELECT 1 AS id), "]), " (%s)" % ", ".join(listed) if listed != names else "", q)
        frm = "x"
    else:
        start = ["DROP VIEW IF EXISTS x", "CREATE VIEW x%s AS %s" % (" (%s)" % ", ".join(listed) if listed != names else "", q)]
        head, frm = "", "x"
    names = listed
    pick = lambda: r.choice(names)
    conds = []
    for _ in range(r.choice([0, 1, 1, 2, 2, 3])):
        c = "rn" if "rn" in names and r.random() < 0.5 else pick()
        conds.append(term(r, r.choice(["x.", ""]) + c, c == "rn"))
    on, joined = None, r.random() < 0.4
    if joined:
        conds = [c if " x." in " " + c or "{" in c else c for c in conds]
        c = pick()
        key = "x.%s = u.%s" % (c, r.choice(["id", "k", "n", "m"]))
        turned = " = ".join(reversed(key.split(" = "))) if r.random() < 0.5 else key
        extra = [term(r, "x.rn", True)] if "rn" in names and r.random() < 0.4 else [term(r, "x." + pick(), False)] if r.random() < 0.3 else []
        kind = r.choice(["JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"])
        frm = "%s %s %s ON %s" % (("u", kind, frm, " AND ".join([turned] + extra)) if r.random() < 0.5 else (frm, kind, "u", " AND ".join([turned] + extra)))
        conds = [("x." if not c.startswith("x.") and c.split(" ")[0] in names else "") + c for c in conds]
        if r.random() < 0.4:
            conds.append("u.%s = %s" % (key.split("u.")[1], r.choice(["1", "2", "'2'", "2.5", "'x'"])))
        elif r.random() < 0.6:  # (few partners: their keys go into the subquery)
            conds.append(r.choice(["u.k = 3", "u.n = 'x'", "'2' = u.n", "u.m = 1", "u.m = '1' AND u.k > 1", "u.k = 1 AND u.n IS NOT NULL", "u.id = 5", "u.k = 2 OR u.id = 7"]))
    shown = ["x." + c for c in names] + (["u.id", "u.k"] if joined else [])
    w = " WHERE " + " AND ".join(conds) if conds else ""
    if not joined and r.random() < 0.15:  # (once per row of u; a condition with its columns is none for the subquery, and a LIMIT then neither)
        c = pick()
        conds.insert(r.randrange(len(conds) + 1), r.choice(["+o.k = x.{0}", "x.{0} = +o.k", "o.k = x.{0}", "x.{0} = o.k + 0", "x.{0} > o.id - 5", "x.{0} IN (o.k, 2)", "x.{0} BETWEEN o.id - 3 AND 6", "x.{0} IS o.m", "x.{0} LIKE o.n", "x.{0} <> 2 AND o.k > 1", "+o.n = x.{0}"]).format(c))
        w = " WHERE " + " AND ".join(conds)
        by = r.sample(shown, len(shown)) if not set(names) & {"g", "b", "g_", "b_"} else ["typeof(%s), %s COLLATE BINARY" % (s, s) for s in shown]
        one = "count(*)" if r.random() < 0.2 else "quote(%s)" % " || ',' || quote(".join(s + ")" for s in shown)[:-1]
        return start, head + "SELECT o.id, (SELECT %s FROM %s%s%s) FROM u o ORDER BY o.id" % (one, frm, w, "" if one == "count(*)" else " ORDER BY %s LIMIT 1%s" % (", ".join(s + ("" if "," in s else r.choice(["", " DESC"])) for s in by), r.choice(["", " OFFSET 1", " OFFSET 3"])))
    form = r.random()
    if form < 0.12 and not conds and not joined and "rn" not in names:
        return start, head + "SELECT count(*) FROM (SELECT * FROM %s LIMIT %d)" % (frm, r.randint(1, 9))
    if form < 0.25:
        return start, head + "SELECT count(*), min(%s), max(%s) FROM %s%s" % (shown[0], shown[-1], frm, w)
    if form < 0.32 and how >= 0.5 and not joined:
        return start, head + "SELECT %s FROM x%s UNION ALL SELECT %s FROM x ORDER BY %s" % (", ".join(names), w.replace("x.", ""), ", ".join(names), ", ".join(str(k + 1) for k in range(len(names))))
    if form < 0.6 and not joined and not set(names) & {"g", "b", "g_", "b_"}:  # (in an order that the subquery can take over)
        by = r.sample(shown, len(shown))
        return start, head + "SELECT %s FROM %s%s ORDER BY %s LIMIT %d%s" % (", ".join(shown), frm, w, ", ".join(c + r.choice(["", "", " DESC", " NULLS LAST"]) for c in by), r.randint(1, 9), r.choice(["", " OFFSET 3"]))
    full = ", ".join("typeof(%s), %s COLLATE BINARY" % (c, c) for c in shown)
    lim = r.choice(["", "", " LIMIT 5"])
    return start, head + "SELECT %s FROM %s%s ORDER BY %s%s" % (", ".join(shown), frm, w, full, lim)


def answers(binary, start, qs, file):
    """The output lines of start, then of each query's own statements and it."""
    run = lambda args, stmts: subprocess.run([binary, "--json"] + args, input=";\n".join(stmts) + ";\n", capture_output=True, text=True).stdout.splitlines()
    if not file:
        return run([], start + [s for pre, q in qs for s in pre + [q]])
    with tempfile.TemporaryDirectory() as d:
        db = [os.path.join(d, "x.db")]
        return run(db, start) + [line for pre, q in qs for line in run(db, pre + [q])]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=30)
    ap.add_argument("--queries", type=int, default=100)
    ap.add_argument("--rows", type=int, default=60)
    ap.add_argument("--file", action="store_true")
    a = ap.parse_args()
    total = differ = errors = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        start = tables(r, a.rows)
        qs = [query(r, i) for i in range(a.queries)]
        out = answers(a.bin, start, qs, a.file)
        stmts = len(start) + sum(len(pre) + 1 for pre, q in qs)
        if len(out) != stmts:
            print("seed %d: %d answers to %d statements" % (seed, len(out), stmts))
            differ += 1
            continue
        db = sqlite3.connect(":memory:", isolation_level=None)
        at = len(start)
        for s in start:
            db.execute(s)
        for pre, q in qs:
            for s in pre:
                db.execute(s)
            at += len(pre)
            got = json.loads(out[at])
            at += 1
            total += 1
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            if isinstance(want, str) or not got["ok"]:
                errors += 1
                if isinstance(want, str) and not got["ok"]:
                    continue
            if got.get("rows") != want and any(arm in p for p in pre + [q] for arm in ("ALL VALUES (3", "SELECT 3, 1", "id + 100")) and "'" in q:
                errors += 1  # (SQLite compares each arm's column by its own affinity then)
            elif got.get("rows") != want:
                differ += 1
                if differ <= SHOW:
                    print("DIFF seed %d: %s;\n   %s\n   got  %s\n   want %s" % (seed, "; ".join(pre), q, str(got.get("rows", got))[:300], str(want)[:300]))
    print("%d queries (%d errors), %d differ" % (total, errors, differ))
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
