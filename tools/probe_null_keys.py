#!/usr/bin/env python3
"""Chains of LEFT JOINs whose keys come from a row that found no partner: LEFT JOIN d ON d.id =
coalesce(c.x, 3), iif(c.x IS NULL, …), sums. In a process that has not read the tables only the
rows whose keys occur are read from the file (cold_join.c rows_of_key). Rows, first rows, groups and
counts against sqlite3 (tools/cold_probes.sh runs it with a process for each query).

  tools/probe_null_keys.py [--bin B] [--seed S] [--rounds N]"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options(20)


def query(r, n):
    m = r.choice([2, 3, 4])
    names, frm = "abcd"[:m], "a"
    for i in range(1, m):
        t, p = names[i], r.choice(names[:i])
        key = r.choice(["%s.x" % p, "%s.y" % p, "coalesce(%s.x, %d)" % (p, r.randrange(9)), "ifnull(%s.y, %d)" % (p, r.randrange(9)), "%s.x + 1" % p, "coalesce(%s.x, a.y)" % p, "iif(%s.x IS NULL, 5, %s.x)" % (p, p)])
        on = "%s.%s = %s" % (t, r.choice(["id", "x", "y"]), key)
        if r.random() < 0.3: on += " AND %s.%s %s %s" % (t, r.choice("xy"), r.choice("<=>"), r.choice(["7", p + ".y", "coalesce(%s.x, 4)" % p]))
        frm += " %s %s ON %s" % (r.choice(["LEFT JOIN", "LEFT JOIN", "JOIN"]), t, on)
    z = names[-1]
    where = r.choice(["", " WHERE a.id < %d" % r.randrange(5, n), " WHERE a.y = %d" % r.randrange(20), " WHERE %s.id IS NULL" % z, " WHERE %s.s > 's2'" % z, " WHERE coalesce(%s.x, 0) = 0" % z])
    ids = ", ".join(t + ".id" for t in names)
    return r.choice(["SELECT %s, %s.s FROM %s%s ORDER BY %s" % (ids, z, frm, where, ids), "SELECT %s FROM %s%s ORDER BY %s LIMIT 7" % (ids, frm, where, ids), "SELECT count(*), count(%s.id) FROM %s%s" % (z, frm, where),
                     "SELECT a.y, count(*), count(%s.id), sum(%s.x) FROM %s%s GROUP BY a.y ORDER BY 1" % (z, z, frm, where), "SELECT %s.s, count(*) FROM %s%s GROUP BY 1 ORDER BY 1" % (z, frm, where),
                     "SELECT a.id, count(%s.id), max(%s.y) FROM %s%s GROUP BY a.id ORDER BY 1" % (z, z, frm, where)])


def main():
    asked = bad = 0
    for i in range(OPT.rounds):
        r = random.Random(OPT.seed * 1000 + i)
        n, load = r.choice([60, 150]), []
        for t in "abcd":
            load.append("CREATE TABLE %s(id INTEGER PRIMARY KEY, x INT, y INT, s TEXT)" % t)
            load.append("INSERT INTO %s(x, y, s) VALUES %s" % (t, ", ".join("(%s, %d, 's%d')" % (r.choice(["NULL", r.randrange(n), r.randrange(n)]), r.randrange(20), r.randrange(30)) for _ in range(n))))
            load += ["CREATE INDEX %s%d ON %s(%s)" % (t, k, t, c) for k, c in enumerate(r.sample(["x", "y", "s", "x, y", "y, x"], r.choice([0, 1, 2])))]
        lite = sqlite3.connect(":memory:")
        for s in load: lite.execute(s)
        qs = [query(r, n) for _ in range(30)]
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for k, q in enumerate(qs):
            asked += 1
            want = [list(x) for x in lite.execute(q)]
            got = json.loads(out[k]).get("rows") if k < len(out) else None
            if got == want: continue
            bad += 1
            if bad <= 4: print("seed %d round %d: %s\n  minidb %s\n  sqlite %s" % (OPT.seed, i, q, str(got)[:400], str(want)[:400]))
    print("%d queries, %d differ" % (asked, bad))
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
