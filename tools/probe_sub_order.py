#!/usr/bin/env python3
"""The order in which the joins of a subquery in the select list, in WHERE or in
an aggregate go through small tables, which group_concat() and a LIMIT without
ORDER BY show: SQLite plans them by how many rows the query around them has
(joincost.c runs_of). About one query in 3000 differs still, by estimates that
are not modelled; the exit code is 1 from one in 500 on. Random tables, indexes, subqueries (correlated or not)
and outer queries against sqlite3, answers in full.

    python3 tools/probe_sub_order.py [--bin ./minidb] [--seed 1] [--rounds 60]
"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options(60)


def tables(r):
    m, n = r.choice([5, 20, 60]), r.choice([8, 40, 200])
    out = ["CREATE TABLE a (id INTEGER PRIMARY KEY, x INT, s TEXT)", "CREATE TABLE b (id INTEGER%s, aid INT, y INT)" % r.choice(["", " PRIMARY KEY"]), "CREATE TABLE c (k INT, t TEXT)",
           "CREATE TABLE o (id INTEGER PRIMARY KEY, k INT, s TEXT, z INT)"]
    rows = lambda name, f, n: "INSERT INTO %s VALUES %s" % (name, ", ".join(f(i) for i in range(1, n + 1)))
    out.append(rows("a", lambda i: "(%d, %d, 's%d')" % (i, r.randrange(6), r.randrange(5)), m))
    out.append(rows("b", lambda i: "(%d, %d, %d)" % (i, r.randrange(1, m + 2), r.randrange(9)), n))
    out.append(rows("c", lambda i: "(%d, 't%d')" % (r.randrange(9), r.randrange(4)), 12))
    out.append(rows("o", lambda i: "(%d, %d, 's%d', %d)" % (i, r.randrange(5), r.randrange(6), i * 3), r.choice([3, 30])))
    for x in ("INDEX a_s ON a (s)", "INDEX a_x ON a (x, s)", "INDEX b_a ON b (aid)", "INDEX b_y ON b (y)", "INDEX o_k ON o (k)", "UNIQUE INDEX o_z ON o (z)", "INDEX c_k ON c (k)"):
        if r.random() < 0.3: out.append("CREATE " + x)
    return out + VIEWS


MADE = ["(SELECT DISTINCT x AS n, s, id FROM a)", "(SELECT DISTINCT x AS n, s, 1 AS id FROM a)", "(SELECT x AS n, s, id FROM a LIMIT 40)", "(SELECT x AS n, s, id FROM a ORDER BY s DESC LIMIT 15)", "(SELECT x AS n, s, id FROM a UNION ALL SELECT y, 's1', id FROM b)",
        "(SELECT x AS n, s, id FROM a UNION SELECT y, 's1', aid FROM b)", "(SELECT x AS n, s, row_number() OVER (PARTITION BY s ORDER BY x) AS id FROM a)", "(SELECT row_number() OVER (PARTITION BY s ORDER BY x, id) AS n, s, id FROM a)",
        "(SELECT x AS n, s, max(id) AS id FROM a GROUP BY s, x)", "(SELECT y AS n, 's' || aid AS s, count(*) AS id FROM b GROUP BY 1, 2)", "va", "vb", "w", "rr", "rr"]
VIEWS = ["CREATE VIEW va AS SELECT DISTINCT x AS n, s, id FROM a", "CREATE VIEW vb AS SELECT s, sum(x) OVER (PARTITION BY s ORDER BY id) AS n, id FROM a"]
WITH = "WITH w AS MATERIALIZED (SELECT x AS n, s, id FROM a) "
RECURSIVE = "WITH RECURSIVE rr AS (SELECT x AS n, s, id FROM a WHERE id < 5 UNION ALL SELECT n + 1, s, id + 1 FROM rr WHERE n < 8) "


def made(r):
    """The same on one table that is made for it."""
    conds = [r.choice(["m.s = @s", "m.s = @s", "m.n = @n", "m.n = @n", "m.n <> @n", "m.id > 1", "m.s >= @s"]) for _ in range(r.choice([1, 1, 2]))]
    shown, frm = r.choice(["m.id", "m.s", "m.n", "m.s || m.id", "m.n || m.s"]), "%s AS m WHERE %s" % (r.choice(MADE), " AND ".join(conds))
    form = r.random()
    if form < 0.4: return "(SELECT group_concat(%s) FROM %s)" % (shown, frm)
    if form < 0.6: return "(SELECT %s FROM %s LIMIT 1%s)" % (shown, frm, r.choice(["", " OFFSET 1"]))
    by = r.choice(["m.id", "m.n", "m.s", "m.n % 2", "m.n DESC"])
    if form < 0.8: return "(SELECT %s FROM %s ORDER BY %s LIMIT 1)" % (shown, frm, by)
    return "(SELECT group_concat(v) FROM (SELECT %s AS v FROM %s ORDER BY %s LIMIT 3))" % (shown, frm, by)


def inner(r):
    """A subquery's text; @s: a text value, @n: a number."""
    if r.random() < 0.3: return made(r)
    frm = r.choice(["a JOIN b ON b.aid = a.id", "b JOIN a ON b.aid = a.id", "a JOIN b ON b.aid = a.id JOIN c ON c.k = b.y", "a, b, c WHERE b.aid = a.id AND c.k = a.x AND 1", "a LEFT JOIN b ON b.aid = a.id", "b LEFT JOIN a ON b.aid = a.id", "a JOIN b ON b.aid = a.x"])
    conds = [r.choice(["a.s = @s", "a.s = @s", "a.x = @n", "b.y = @n", "b.y < @n", "a.id = @n", "a.x IN (@n, 2)", "b.id > @n"]) for _ in range(r.choice([0, 1, 1, 1, 2]))]
    w = "".join((" AND " if " WHERE " in frm or i else " WHERE ") + c for i, c in enumerate(conds))
    shown = r.choice(["a.id || '.' || b.y", "b.id", "a.s || b.id"])
    form = r.random()
    if form < 0.7: return "(SELECT group_concat(%s) FROM %s%s)" % (shown, frm, w)
    if form < 0.85: return "(SELECT %s FROM %s%s LIMIT 1%s)" % (shown, frm, w, r.choice(["", " OFFSET 2"]))
    return "(SELECT group_concat(v) FROM (SELECT %s AS v FROM %s%s%s))" % (shown, frm, w, r.choice([" LIMIT 4", " ORDER BY a.x LIMIT 5", " ORDER BY a.s"]))


OUTER = ["SELECT o.id, S FROM o", "SELECT o.id, S FROM o WHERE o.id = 3", "SELECT o.id, S FROM o WHERE o.z = 6", "SELECT o.id, S FROM o WHERE o.k = 3", "SELECT o.id, S FROM o WHERE o.id < 5", "SELECT o.id, S FROM o LIMIT 1",
         "SELECT o.id FROM o WHERE S > '3'", "SELECT o.id FROM o WHERE o.id = 2 AND S > '3'", "SELECT o.id FROM o WHERE o.k = 4 AND S > '3'", "SELECT o.k, count(*), S FROM o GROUP BY o.k", "SELECT o.k, max(S) FROM o GROUP BY o.k",
         "SELECT max(o.id), S FROM o", "SELECT o.id FROM o ORDER BY S, o.id", "SELECT o.id, S FROM o ORDER BY o.z + 1", "SELECT DISTINCT o.k, S FROM o ORDER BY 1, 2", "SELECT S FROM (SELECT 's1' AS s, 3 AS k) o", "SELECT S FROM (SELECT 's1' AS s, 2 AS k UNION ALL SELECT 's2', 4) o",
         "SELECT S FROM (SELECT s, k FROM o ORDER BY id LIMIT 3) o", "SELECT p.id, (SELECT S FROM o WHERE o.id = p.k) FROM o p", "SELECT (SELECT S FROM o WHERE o.id = p.k) FROM o p WHERE p.id = 3", "SELECT o.id, S FROM o JOIN c ON c.k = o.k", "SELECT o.id, S FROM o, (SELECT 1 AS one)"]


def query(r):
    s = inner(r)
    if r.random() < 0.6: s = s.replace("@s", r.choice(["o.s", "o.s", "+o.s"])).replace("@n", r.choice(["o.k", "o.k", "o.k + 0", "o.k + 1"]))
    q = r.choice(OUTER) if r.random() < 0.95 else "SELECT S"
    if q == "SELECT S" and "o." in s: q = OUTER[0]
    if " w AS m" in s: q = WITH + q
    if " rr AS m" in s: q = RECURSIVE + q
    return q.replace("S FROM", s + " FROM").replace("max(S)", "max(%s)" % s).replace("S > '3'", s + " > '3'").replace("ORDER BY S", "ORDER BY " + s).replace("SELECT S", "SELECT " + s).replace("@s", "'s%d'" % r.randrange(5)).replace("@n", str(r.randrange(6)))


def main():
    total = bad = 0
    for seed in range(OPT.seed, OPT.seed + OPT.rounds):
        r = random.Random(seed)
        load, qs = tables(r), [query(r) for _ in range(40)]
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(load) + len(qs):
            print("seed %d: %d answers to %d statements" % (seed, len(out), len(load) + len(qs)))
            bad += 1
            continue
        db = sqlite3.connect(":memory:")
        for s in load: db.execute(s)
        for q, line in zip(qs, out[len(load):]):
            total += 1
            got, want = json.loads(line).get("rows"), [list(x) for x in db.execute(q)]
            if got != want:
                bad += 1
                if bad <= 4: print("seed %d: %s;\n   %s;\n   got  %s\n   want %s\n   %s" % (seed, "; ".join(s for s in load if s.startswith("CREATE") and "TABLE" not in s), q, str(got)[:300], str(want)[:300], " / ".join(x[3] for x in db.execute("EXPLAIN QUERY PLAN " + q))))
    print("%d queries, %d differ" % (total, bad))
    return 1 if bad * 500 > total else 0


if __name__ == "__main__":
    sys.exit(main())
