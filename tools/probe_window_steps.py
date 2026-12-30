#!/usr/bin/env python3
"""Several window functions in one query, over small tables with ties and equal values that are not the same:
which window's order the rows have when the next function is computed shows in row_number(), sums and lists of
equal rows. SQLite computes the last window first, but one that ORDER BY names (by number, alias or written out)
before all others (window.c window_steps). Two to four functions, windows alike and not, inside expressions,
over groups, over joins, ROWS frames, with LIMIT and as subqueries that keep the first of each part;
each against sqlite3.

  tools/probe_window_steps.py [--bin B] [--seed S] [--rounds N]"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options(60)
from probe_end_rows import table

FUNCTIONS = ["row_number()", "row_number()", "rank()", "dense_rank()", "ntile(3)", "count(*)", "sum(X)", "group_concat(X)", "first_value(X)", "last_value(X)", "lag(X)", "max(X)", "nth_value(X, 2)"]


def query(r):
    form = r.choice(["plain", "plain", "groups", "join", "first"])
    cols = {"groups": ["k", "count(*)", "max(id)"], "join": ["t.d", "u.d", "t.k", "u.b", "t.id"]}.get(form, ["d", "b", "k", "id"])
    col, desc = lambda: r.choice(cols), lambda: r.choice(["", " DESC"])

    def call():
        by = r.choice(["", " ORDER BY %s%s" % (col(), desc()), " ORDER BY %s%s" % (col(), desc()), " ORDER BY %s, %s%s" % (col(), col(), desc())])
        frame = " ROWS BETWEEN 1 PRECEDING AND CURRENT ROW" if by and r.random() < 0.15 else ""
        return r.choice(FUNCTIONS).replace("X", col()) + " OVER (%s%s%s)" % (r.choice(["", "PARTITION BY " + col()]), by, frame) + r.choice(["", "", "", " || 'x'"])

    n = r.choice([1, 2, 2, 3, 4])
    calls = [call() for _ in range(n)]
    if n > 1 and r.random() < 0.3: calls[1] = calls[0]
    where = r.choice(["", " WHERE k > 3", " WHERE d > 1", " WHERE b = 2", " WHERE k IN (1, 2, 3)"])
    if form == "first": return "SELECT * FROM (SELECT id, %s AS rn FROM t%s) WHERE rn <= 2%s" % (", ".join(calls[:-1] + ["row_number() OVER (PARTITION BY %s ORDER BY %s%s)" % (col(), col(), desc())]), where, r.choice(["", " ORDER BY rn"]))
    by = r.choice([""] + [" ORDER BY " + ", ".join(str(x) + desc() for x in r.sample(range(1, n + 2), r.choice([1, 1, 2]) if n else 1))] * 3 + [" ORDER BY " + r.choice(calls), " ORDER BY x1" + desc()])
    frm = {"groups": "t%s GROUP BY k" % where, "join": "t JOIN u ON u.k = t.k%s" % where.replace("WHERE ", "WHERE t.")}.get(form, "t" + where)
    return "SELECT %s, %s FROM %s%s%s" % ({"groups": "k", "join": "t.id, u.id"}.get(form, "id"), ", ".join("%s AS x%d" % (c, i + 1) for i, c in enumerate(calls)), frm, by, r.choice(["", "", " LIMIT 4"]))


def main():
    asked = bad = 0
    for n in range(OPT.rounds):
        r = random.Random(OPT.seed * 1000 + n)
        load = table(r, "t") + table(r, "u")
        lite = sqlite3.connect(":memory:")
        for s in load: lite.execute(s)
        qs = [query(r) for _ in range(40)]
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            asked += 1
            want = [list(x) for x in lite.execute(q)]
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            if repr(got.get("rows")) == repr(want): continue
            bad += 1
            if bad <= 6: print("seed %d round %d: %s\n  %s\n  minidb %s\n  sqlite %s" % (OPT.seed, n, q, "; ".join(x for x in load if "INDEX" in x or "CREATE" in x), got.get("rows", got), want))
    print("%d queries, %d differ" % (asked, bad))
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
