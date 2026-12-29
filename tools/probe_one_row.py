#!/usr/bin/env python3
"""Joins with an item of one row (parameters, totals: WITH p AS (SELECT
avg(a) AS m FROM t) … FROM t, p WHERE t.a > p.m), or of one or none (LIMIT 1, a
table's row by its key), whose columns become subqueries (onerow.c), against
sqlite3: WITH tables, subqueries, views and stored tables, at any place of FROM, named with and without their name, by names that others have
too, in WHERE, ON, GROUP BY, HAVING, ORDER BY, aggregates, windows, subqueries
and *; texts of a NOCASE column, values of every type, conditions that no row
passes. Tables of 5000 rows (and small ones, which are read as before).

    python3 tools/probe_one_row.py [--bin ./minidb] [--seed 1] [--rounds 20]
"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options
from wrap_shell import equal

OPT = options(20)
QUERIES = 60


def tables(r):
    n = r.choice([5000, 5000, 6000, 40])
    out = ["CREATE TABLE t (id INTEGER PRIMARY KEY, k INT, a REAL, s TEXT%s, m)" % r.choice(["", " COLLATE NOCASE"]),
           "CREATE TABLE u (id INTEGER PRIMARY KEY, g INT, name TEXT%s, a INT)" % r.choice(["", " COLLATE NOCASE"])]
    rows = ["(%d, %s, %.2f, %s, %s)" % (i, r.choice(["NULL", r.randrange(40), r.randrange(40), r.randrange(40)]), r.randrange(4000) / 4, r.choice(["'a'", "'A'", "'b'", "'c'", "'10'", "NULL"]), r.choice(["1", "2.5", "'x'", "'3'", "NULL", "7"])) for i in range(1, n + 1)]
    out += ["INSERT INTO t VALUES " + ", ".join(rows[i:i + 1000]) for i in range(0, n, 1000)]
    out.append("INSERT INTO u VALUES " + ", ".join("(%d, %d, %s, %d)" % (i, i % 5, r.choice(["'a'", "'B'", "'c%d'" % i]), i % 9) for i in range(1, 31)))
    for c in ("t (k)", "t (a)", "t (s)", "u (g)"):
        if r.random() < 0.3: out.append("CREATE INDEX i%d ON %s" % (len(out), c))
    out.append("CREATE VIEW vp AS SELECT max(k) AS hi, min(k) AS lo, max(s) AS w FROM t")
    return out


def one(r):
    """A query of one row, and its columns (name -> kind)."""
    kind = r.randrange(12)
    x, y = r.randrange(40), r.randrange(900)
    if kind == 0: return "SELECT %d AS lo, %d AS hi" % (x, x + r.randrange(12)), {"lo": "k", "hi": "k"}
    if kind == 1: return "SELECT avg(a) AS mid, count(*) AS n FROM t%s" % r.choice(["", " WHERE k = %d" % x, " WHERE k > 900"]), {"mid": "a", "n": "n"}
    if kind == 2: return "SELECT max(k) AS k, sum(a) AS tot FROM t WHERE id %% 7 = %d" % (x % 9), {"k": "k", "tot": "n"}
    if kind == 3: return "SELECT max(name) AS w, min(a) AS a FROM u", {"w": "s", "a": "a"}
    if kind == 4: return "SELECT %s AS w, %s AS v" % (r.choice(["'a'", "'B'", "10", "'10'", "NULL"]), r.choice(["1", "'3'", "2.5", "'x'", "NULL"])), {"w": "s", "v": "m"}
    if kind == 5: return "SELECT * FROM (SELECT count(*) AS n, max(m) AS v FROM t)", {"n": "n", "v": "m"}
    if kind == 6: return "SELECT hi, lo, w FROM vp", {"hi": "k", "lo": "k", "w": "s"}
    if kind == 7: return "VALUES (%d, %.2f)" % (x, y / 4), {"column1": "k", "column2": "a"}
    # one row or none
    i = r.choice([r.randrange(1, 40), r.randrange(1, 5000), 99999])
    if kind == 8: return "SELECT %s FROM t WHERE %s" % (r.choice(["k, a, s", "*"]), r.choice(["id = %d", "%d = id", "rowid = %d", "id = %d AND k < 30"]) % i), {"k": "k", "a": "a", "s": "s"}
    if kind == 9: return "SELECT x.k AS lo, u.name AS w, x.a AS mid FROM t x %s u ON u.id = x.k WHERE x.id = %d" % (r.choice(["JOIN", "LEFT JOIN"]), i), {"lo": "k", "w": "s", "mid": "a"}
    if kind == 10: return "SELECT k AS hi, m AS v FROM t WHERE k = %d ORDER BY id LIMIT %d" % (x, r.choice([1, 1, 0])), {"hi": "k", "v": "m"}
    return "SELECT max(a) AS a, count(*) AS n FROM t WHERE k > %d HAVING count(*) > %d" % (x, r.choice([0, 500])), {"a": "a", "n": "n"}


COLS = {"k": ["t.k", "k", "t.id", "id"], "a": ["t.a", "a"], "s": ["t.s", "s"], "m": ["t.m", "m"], "n": ["t.id", "t.k"]}


def query(r, i):
    first, ctes = [], []
    items = []
    keyed = []
    for j in range(r.choice([1, 1, 1, 2])):
        q, cols = one(r)
        name = r.choice(["p", "q", "params"]) if not j else "z"
        how = r.random()
        if r.random() < 0.25:  # a stored table, its row asked for by the key
            keyed.append(r.choice(["{0}.id = {1}", "{1} = {0}.id", "{0}.rowid = {1}"]).format(name, r.choice([3, 17, 28, 99999])))
            items.append(r.choice([("t " + name, name, {"k": "k", "a": "a", "s": "s", "m": "m"}), ("u " + name, name, {"g": "k", "name": "s", "a": "a"})]))
            continue
        if how < 0.5:
            ctes.append("%s AS %s(%s)" % (name, r.choice(["", "", "", "MATERIALIZED "]), q))
            item = name
            if r.random() < 0.2:
                item, name = name + " " + name + "x", name + "x"
        elif how < 0.85: item = "(%s) %s" % (q, r.choice(["", "AS "]) + name)
        elif q[0] == "S":
            first.append("CREATE VIEW w%d_%d AS %s" % (i, j, q))
            item = "w%d_%d %s" % (i, j, name)
        else: item = "(%s) %s" % (q, name)
        items.append((item, name, cols))
    refs = [(n, c, k) for _, n, cs in items for c, k in cs.items()]

    def ref(kind=None):
        n, c, k = r.choice([x for x in refs if x[2] == kind] or refs)
        return (c if r.random() < 0.35 else "%s.%s" % (n, c)), k

    def cond():
        x, k = ref()
        t = r.choice(COLS[k])
        f = r.random()
        if f < 0.55: return "%s %s %s" % (r.choice([(t, r.choice(["=", "<", ">", "<=", ">=", "<>", "IS"]), x), (x, r.choice(["=", ">", "<="]), t)]))
        if f < 0.7: return "%s BETWEEN %s AND %s" % (t, x, ref(k)[0])
        if f < 0.8: return "%s IN (%s, %s, 3)" % (t, x, ref(k)[0])
        if f < 0.9: return "(%s = %s OR %s = 5)" % (t, x, t)
        return "%s - 1 < %s" % (t, x)

    # FROM
    others = ["t"]
    if r.random() < 0.3: others.append("u")
    frm, on = "", []
    seq = [("t", None)] + [(it[0], it) for it in items]
    if len(others) > 1: seq.append(("u", None))
    r.shuffle(seq)
    seen = set()
    for j, (text, it) in enumerate(seq):
        seen.add(text)
        if not j: frm = text; continue
        how = r.random()
        if text == "u" and "t" in seen: frm += r.choice([" JOIN u ON u.id = t.k", " JOIN u ON u.id = t.k", " LEFT JOIN u ON u.id = t.k"])
        elif text == "t" and "u" in seen: frm += " JOIN t ON t.k = u.id"
        elif it and "t" in seen and how < 0.25: frm += " JOIN %s ON %s" % (text, "t.%s >= %s.%s" % ({"k": "k", "a": "a", "s": "s", "m": "m", "n": "id"}[list(it[2].values())[0]], it[1], list(it[2])[0]))
        else: frm += r.choice([", ", " CROSS JOIN ", " JOIN "]) + text
    where = [cond() for _ in range(r.choice([0, 1, 1, 1, 2]))] + keyed
    r.shuffle(where)
    if r.random() < 0.1: where.append("t.id < 0")
    w = " WHERE " + " AND ".join(where) if where else ""
    form = r.randrange(10)
    x, y = ref()[0], ref()[0]
    if form == 0: q = "SELECT count(*), sum(t.a), %s FROM %s%s" % (x, frm, w)
    elif form == 1: q = "SELECT count(*) * 100.0 / %s, max(t.id), max(t.a - %s) FROM %s%s" % (ref("n")[0], ref("a")[0], frm, w)
    elif form == 2: q = "SELECT t.k, count(*), %s FROM %s%s GROUP BY %s%s" % (x, frm, w, r.choice(["t.k", "t.k, %s" % x, "%s, t.k" % x, "1, 3"]), r.choice(["", " HAVING count(*) > %s" % ref("k")[0], " ORDER BY %s, 2, 1" % y]))
    elif form == 3: q = "SELECT %s FROM %s%s ORDER BY t.id LIMIT %d" % (r.choice(["*", "t.*, " + x, "%s.*, t.id" % items[0][1], "t.id, %s AS a, %s AS lo" % (x, y)]), frm, w, r.choice([1, 5, 50]))
    elif form == 4: q = "SELECT t.id, t.a - %s AS d FROM %s%s ORDER BY %s, t.id LIMIT 7" % (ref("a")[0], frm, w, r.choice(["d", "d DESC", "t.a - %s" % ref("a")[0], "abs(t.a - %s)" % ref("a")[0]]))
    elif form == 5: q = "SELECT t.id, %s FROM %s%s ORDER BY %s, t.id LIMIT 9" % (x, frm, w, r.choice([x, y, "2", "t.s"]))
    elif form == 6: q = "SELECT %s, count(*) FROM %s%s GROUP BY 1" % (r.choice([x, "t.s || %s" % x, "CASE WHEN t.k > %s THEN %s ELSE 'no' END" % (ref("k")[0], y)]), frm, w)
    elif form == 7:
        inner = r.choice(["(SELECT count(*) FROM u u2 WHERE u2.g < %s AND u2.id = t.k)" % x, "(SELECT max(u2.name) FROM u u2 WHERE u2.id = %s)" % x, "EXISTS (SELECT 1 FROM t t2 WHERE t2.k = t.k AND t2.id < %s)" % x, "(SELECT %s)" % x])
        q = "SELECT t.id, %s FROM %s%s ORDER BY t.id LIMIT 20" % (inner, frm, w)
    elif form == 8: q = "SELECT DISTINCT %s, %s FROM %s%s ORDER BY 1, 2 LIMIT 15" % (x, r.choice(["t.k", "quote(t.m)", y]), frm, w)
    else: q = "SELECT * FROM (SELECT t.id, t.k, row_number() OVER (PARTITION BY t.k ORDER BY t.a %s, t.id) AS rn, %s AS v FROM %s%s) WHERE rn < 3 ORDER BY id LIMIT 25" % (r.choice(["", "DESC", "- %s" % ref("a")[0]]), x, frm, w)
    if r.random() < 0.12: q = "SELECT u.id, (%s) FROM u WHERE u.id < 4" % ("SELECT count(*) FROM %s%s%s u.id > 0" % (frm.replace(" JOIN u ON u.id = t.k", "").replace(" LEFT", ""), w, " AND" if w else " WHERE")) if "u" not in seen else q
    return first, ("WITH " + ", ".join(ctes) + " " if ctes else "") + q


def main():
    total = bad = failed = 0
    for seed in range(OPT.seed, OPT.seed + OPT.rounds):
        r = random.Random(seed)
        load = tables(r)
        qs = [query(r, i) for i in range(QUERIES)]
        script = load + [s for f, q in qs for s in f + [q]]
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(script) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(script):
            print("seed %d: %d answers to %d statements" % (seed, len(out), len(script)))
            bad += 1
            continue
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load: db.execute(s)
        at = len(load)
        for first, q in qs:
            for s in first: db.execute(s)
            got = json.loads(out[at + len(first)])
            at += len(first) + 1
            total += 1
            try:
                cur = db.execute(q)
                want = [list(x) for x in cur]
                names = [d[0] for d in cur.description]
            except sqlite3.Error as e:
                want, names = str(e), None
                failed += 1
            if isinstance(want, str) != (not got["ok"]) or (got["ok"] and (not equal(got["rows"], want) or got["columns"] != names)):
                bad += 1
                if bad <= 5: print("seed %d: %s;\n   %s;\n   got  %s %s\n   want %s %s" % (seed, ";\n   ".join(s for s in load if s[0] == "C"), ";\n   ".join(first + [q]), got.get("columns"), str(got.get("rows", got))[:300], names, str(want)[:300]))
    print("%d queries, %d fail in both, %d differ" % (total, failed, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
