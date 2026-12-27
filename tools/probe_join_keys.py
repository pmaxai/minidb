#!/usr/bin/env python3
"""The order of the rows of joins of three to five tables that share keys
(a.k = b.k AND b.k = c.k …), against sqlite3: SQLite looks up a by c.k then,
too (joinplan.c derive_equal, jointerms.c equal_twins), and which loops it
picks shows without ORDER BY. Random widths, keys and indexes, WITHOUT ROWID,
conditions, now and then LEFT JOIN, ORDER BY with ties, GROUP BY, LIMIT. Compared
where two versions of SQLite agree (two_sqlites.py). Exit 1 if the rows
themselves differ, or the order of more than 1 in 100.

    python3 tools/probe_join_keys.py [--bin ./minidb] [--seed 1] [--rounds 60] [--queries 8] [--show 3]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

import two_sqlites

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TYPES = ["INT", "INT", "TEXT", "VARCHAR(40)", "REAL", "INTEGER", "VARCHAR(400)", "CHAR(10)"]


def tables(r, names):
    load, keyed = [], {}
    for x in names:
        keyed[x] = r.random() < 0.3
        key = r.choice(["PRIMARY KEY (k, j)", "PRIMARY KEY (j, k)"]) if keyed[x] else r.choice(["UNIQUE (k, j)", "UNIQUE (j, k)", "UNIQUE (k)", "", "id INTEGER PRIMARY KEY"])
        first = ["id INTEGER PRIMARY KEY"] if key.startswith("id") else []
        cols = first + ["k INT", "j INT", "v " + r.choice(TYPES), "w " + r.choice(TYPES)] + ([key] if key and not first else [])
        load.append("CREATE TABLE %s (%s)%s" % (x, ", ".join(cols), " WITHOUT ROWID" if keyed[x] else ""))
        if r.random() < 0.3:
            load.append("CREATE INDEX i_%s ON %s (%s)" % (x, x, r.choice(["k", "j", "j, v", "k, w"])))
        load.append("INSERT OR IGNORE INTO %s (k, j, v, w) VALUES " % x + ",".join("(%d,%d,%d,%d)" % (r.randint(1, 12), r.randint(1, 40), r.randint(0, 5), r.randint(0, 9)) for _ in range(r.choice([8, 30, 60]))))
    return load, keyed


def query(r, names, keyed):
    frm = names[0]
    for i, x in enumerate(names[1:], 1):
        other = r.choice(names[:i]) if r.random() < 0.5 else names[0]
        on = "%s.%s = %s.%s" % (x, r.choice("kkj"), other, r.choice("kkj"))
        if r.random() < 0.1:
            on = " = ".join(reversed(on.split(" = ")))
        frm += " %s %s ON %s" % ("LEFT JOIN" if r.random() < 0.06 else "JOIN", x, on)
    w = [r.choice(["%s.v = 3", "%s.k < 5", "%s.j = 7", "%s.w IN (1, 2)", "%s.k = 2", "%s.v > 1", "%s.k = 4", "%s.j BETWEEN 3 AND 30"]) % r.choice(names) for _ in range(r.choice([0, 1, 1, 2]))]
    where = " WHERE " + " AND ".join(w) if w else ""
    show = ", ".join("%s.k, %s.j" % (x, x) if keyed[x] else "%s.rowid" % x for x in names)
    k = r.random()
    if k < 0.1:
        return "SELECT %s FROM %s%s ORDER BY %s.%s%s" % (show, frm, where, r.choice(names), r.choice("kjv"), r.choice(["", " LIMIT 5"]))
    if k < 0.15:
        x = r.choice(names)
        return "SELECT %s.k, count(*), group_concat(%s.j) FROM %s%s GROUP BY %s.k" % (x, r.choice(names), frm, where, x)
    return "SELECT %s FROM %s%s%s" % (show, frm, where, " LIMIT 4" if k > 0.95 else "")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    ap.add_argument("--queries", type=int, default=8)
    ap.add_argument("--show", type=int, default=3)
    a = ap.parse_args()
    total = other = wrong = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        names = "abcde"[: r.choice([3, 4, 4, 5])]
        load, keyed = tables(r, names)
        qs = [query(r, names, keyed) for _ in range(a.queries)]
        both = two_sqlites.both(load + qs)[len(load):]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, (q, (new, old)) in enumerate(zip(qs, both)):
            if new != old or isinstance(new, str):
                continue
            total += 1
            got = json.loads(out[i]).get("rows") if i < len(out) else None
            if got == new:
                continue
            bad = got is None or ("LIMIT" not in q and "group_concat" not in q and sorted(map(str, got)) != sorted(map(str, new)))
            wrong += bad
            other += 1
            if other <= a.show or bad:
                lite = sqlite3.connect(":memory:")
                for s in load:
                    lite.execute(s)
                print("%s seed %d: %s\n  %s\n  sqlite %s" % ("WRONG" if bad else "ORDER", seed, q, "; ".join(s for s in load if "INSERT" not in s), " | ".join(x[3] for x in lite.execute("EXPLAIN QUERY PLAN " + q))))
    print("%d joins, %d in another order, %d wrong" % (total, other, wrong))
    sys.exit(1 if wrong or other * 100 > total else 0)


if __name__ == "__main__":
    main()
