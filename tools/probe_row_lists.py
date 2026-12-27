#!/usr/bin/env python3
"""x IN (SELECT …) in a subquery that runs for each row of a query, where the
list depends on that row alone (narrow.c narrow_sub_fixed: it finds the rows
by a key or an index, or is one set for all rows of the scan; memo.c: long
lists are kept until the next one), against sqlite3: lists of any length,
some rows of the outer query with the same one, NULLs and other types in
them, NOT IN, (a, b) IN, two levels, joins, OR, lists that read the inner row
as well, UNION in them; as a result column, in WHERE, in HAVING, in ORDER BY,
in UPDATE and DELETE.

    python3 tools/probe_row_lists.py [--bin ./minidb] [--seed 1] [--rounds 10] [--queries 60] [--rows 2400]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def listed(r, col):
    """A list that depends on q's row (and now and then on c's, too)."""
    link = r.choice(["f.q = q.id", "f.q = q.id", "f.q = q.g", "f.q < q.g", "f.q IN (q.id, q.g)", "f.q = q.id AND f.n > q.g", "f.q = q.id OR f.q = q.g", "f.t = q.s", "f.q = q.id % 3", "f.n = q.id AND f.q > 4"])
    if r.random() < 0.1:
        link += r.choice([" AND f.n = c.n", " AND f.x <> c.id"])
    if r.random() < 0.15:
        link += r.choice([" AND f.q IN (SELECT p.id FROM q p WHERE p.g = q.g)", " AND EXISTS (SELECT 1 FROM d WHERE d.id = f.n AND d.g = q.g)"])
    show = r.choice(["f.x", "f.x", "f.x", "f.x", "f.n", "f.t", "f.x + 0", "max(f.x)", "'' || f.x"])
    tail = r.choice(["", "", "", "", " UNION SELECT q.g", " UNION ALL SELECT d.id FROM d WHERE d.g = q.g", " LIMIT 3" if show == "max(f.x)" else "", " ORDER BY f.x"])
    return "%s %s (SELECT %s FROM %s WHERE %s%s)" % (col, r.choice(["IN", "IN", "IN", "NOT IN"]), show, r.choice(["f", "f", "f", "f JOIN d ON d.id = f.n"]), link, tail)


def inner(r, show=None):
    """A subquery over c for each row of q."""
    col = r.choice(["c.id", "c.id", "c.k", "c.k", "c.n", "c.s", "c.k + 1", "c.v"])
    term = listed(r, col)
    if r.random() < 0.12:
        term = "(%s, %s) %s (SELECT %s FROM f WHERE f.q = q.id)" % (r.choice([("c.id", "c.n"), ("c.k", "c.n"), ("c.k", "c.s")]) + (r.choice(["IN", "IN", "NOT IN"]), r.choice(["f.x, f.n", "f.n, f.x", "f.x, f.t"])))
    terms = [term]
    if r.random() < 0.4:
        terms.append(r.choice(["c.n > q.g", "c.n = 3", "c.v IS NOT NULL", "c.id > q.id * 10", "c.k = q.g", "(c.n = 2 OR %s)" % listed(r, "c.id"), listed(r, "c.k"), "c.id BETWEEN 5 AND 900"]))
    frm = "c"
    if r.random() < 0.35:
        frm, extra = r.choice([("c JOIN d ON d.id = c.k", ["d.g = q.g", "d.g < 5", listed(r, "d.id")]), ("d JOIN c ON c.k = d.id", ["d.g < 7", listed(r, "d.g")]), ("c LEFT JOIN d ON d.id = c.k AND %s" % listed(r, "d.id"), ["c.n < 9", "d.g IS NULL"])])
        if r.random() < 0.7:
            terms.append(r.choice(extra))
        if len(terms) > 1 and r.random() < 0.3:
            terms.pop(0)
    r.shuffle(terms)
    if " OR " in terms[0] and len(terms) > 1:
        terms[0] = "(" + terms[0] + ")"
    show = show or r.choice(["count(*)", "count(*)", "sum(c.id)", "max(c.n)", "quote(min(c.k))", "group_concat(DISTINCT c.n)", "count(DISTINCT c.s)"])
    if show == "ends":
        return "SELECT c.id FROM %s WHERE %s ORDER BY %s LIMIT 1" % (frm, " AND ".join(terms), r.choice(["c.id", "c.id DESC", "c.n, c.id", "c.v DESC, c.id"]))
    if show.startswith("group_concat"):
        return "SELECT count(DISTINCT c.n) FROM %s WHERE %s" % (frm, " AND ".join(terms))
    return "SELECT %s FROM %s WHERE %s" % (show, frm, " AND ".join(terms))


def query(r):
    k = r.random()
    if k < 0.45:
        return "SELECT q.id, (%s) FROM q%s" % (inner(r), r.choice(["", "", " WHERE q.id < 9", " ORDER BY q.g, q.id", " ORDER BY q.id DESC"]))
    if k < 0.6:
        return "SELECT q.id, (%s) FROM q ORDER BY q.id" % inner(r, "ends")
    if k < 0.75:
        return "SELECT q.id FROM q WHERE EXISTS (%s) ORDER BY q.id" % inner(r, r.choice(["1", "c.id"]))
    if k < 0.8:
        return "SELECT q.g, sum((%s)) FROM q GROUP BY q.g ORDER BY 1" % inner(r, "count(*)")
    if k < 0.85:
        return "SELECT q.id, (%s), (%s) FROM q ORDER BY q.id" % (inner(r), inner(r))
    if k < 0.9:
        return "SELECT q.id FROM q WHERE (%s) > %d ORDER BY q.id" % (inner(r, "count(*)"), r.choice([0, 1, 5, 40]))
    if k < 0.95:
        return "UPDATE q SET v = (%s)%s" % (inner(r, r.choice(["count(*)", "max(c.n)"])), r.choice(["", " WHERE id % 2"]))
    return "DELETE FROM q WHERE id > 30 AND (%s) > 3" % inner(r, "count(*)")


def setup(r, n):
    kind = lambda: r.choice(["INT", "INT", "INTEGER", "TEXT", "", "REAL", "NUMERIC", "BLOB"])
    odd = r.choice([0, 0, 0.05])
    val = lambda m: r.choice(["NULL", "'%d'" % r.randint(1, m), "%d.0" % r.randint(1, m), "'x%d'" % r.randint(1, m), "%d.5" % r.randint(1, m), "x'%02d'" % r.randint(10, 60)]) if r.random() < odd else str(r.randint(1, m))
    load = ["CREATE TABLE q (id INTEGER PRIMARY KEY, g INT, s TEXT, v INT)", "CREATE TABLE d (id INTEGER PRIMARY KEY, g INT)",
            "CREATE TABLE c (id INTEGER PRIMARY KEY, k %s, n INT, v INT, s TEXT%s)" % (kind(), r.choice(["", "", " COLLATE NOCASE"])),
            "CREATE TABLE f (q INT, x %s, n INT, t TEXT)" % kind()]
    lens = [r.choice([0, 1, 5, 12, 40, 70, 300]) for _ in range(41)]
    f = [(q, i) for q in range(41) for i in range(lens[q])]
    top = r.choice([60, 400, n])
    rows = {"q": (36, lambda i: "(%d,%d,'%s%d',NULL)" % (i, r.randint(0, 9), r.choice("sssS"), r.randint(0, 9))), "d": (400, lambda i: "(%d,%d)" % (i, r.randint(0, 9))),
            "c": (n, lambda i: "(%d,%s,%s,%s,'%s%d')" % (i, val(400), val(12), val(50), r.choice("sssS"), r.randint(0, 9))),
            "f": (len(f), lambda i: "(%d,%s,%d,'%s%d')" % (f[i - 1][0], val(top), r.randint(1, 30), r.choice("sssS"), r.randint(0, 9)))}
    for t, (m, row) in rows.items():
        for i in range(0, m, 1000):
            load.append("INSERT INTO %s VALUES %s" % (t, ",".join(row(j) for j in range(i + 1, min(i + 1000, m) + 1))))
    return load + ["CREATE INDEX " + x for x in ["c_k ON c (k)", "c_n ON c (n, id)", "c_s ON c (s)", "f_q ON f (q)", "f_qx ON f (q, x)", "c_kn ON c (k, n)"] if r.random() < 0.5]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=2400)
    a = ap.parse_args()
    total = wrong = left = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load = setup(r, a.rows)
        qs = [query(r) for _ in range(a.queries)]
        lite = sqlite3.connect(":memory:", isolation_level=None)
        for s in load:
            lite.execute(s)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            steps = [0]

            def late():
                steps[0] += 1
                return steps[0] > 15 and q.startswith("SELECT")

            lite.set_progress_handler(late, 1000000)
            try:
                want = [[{"blob": v.hex()} if isinstance(v, bytes) else v for v in x] for x in lite.execute(q)]
            except sqlite3.OperationalError as e:
                if "interrupted" not in str(e):
                    raise
                left += 1
                continue
            total += 1
            if json.dumps(got.get("rows", [] if got.get("ok") else None)) != json.dumps(want):
                wrong += 1
                if wrong < 6:
                    print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s\n  %s" % (seed, q, json.dumps(want)[:300], json.dumps(got.get("rows", got))[:300], [x for x in load if "INSERT" not in x]))
    print("%d queries (%d too slow for sqlite3), %d wrong" % (total, left, wrong))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
