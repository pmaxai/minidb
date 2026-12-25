#!/usr/bin/env python3
"""Window functions where the order of equal rows shows: row_number, lag,
ntile and running sums over few values, one to three windows in a query, over
the groups of GROUP BY, the rows of a table (with random indexes), a join or a
subquery. The rows and the values have to come as sqlite3 has them, with
nothing sorted before the comparison: SQLite does the last window first, sorts
for each new one, and takes the directions of GROUP BY from it.

usage: tools/probe_window_ties.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def setup(r, rows):
    out = ["CREATE TABLE w (id INTEGER PRIMARY KEY, g TEXT, s INT, n TEXT)", "CREATE TABLE u (g TEXT, k INT)",
           "INSERT INTO w VALUES " + ", ".join("(%d, %s, %s, '%s')" % (i, r.choice(["'a'", "'b'", "'c'", "NULL"]), r.choice(["NULL"] + [str(x) for x in range(6)]), r.choice(["lost", "order", "parcel", "x", "y", "z"])) for i in range(1, r.randint(rows // 2, rows) + 1)),
           "INSERT INTO u VALUES ('a', 1), ('b', 2), ('c', 1), ('b', 3)"]
    for i in range(r.choice([0, 0, 1, 2])):
        out.append("CREATE INDEX i%d ON w (%s)" % (i, ", ".join(c + r.choice(["", "", " DESC"]) for c in r.sample(["g", "s", "n"], r.choice([1, 2, 2])))))
    return out


def window(r, cols, vals):
    """one call; cols: what the rows are told apart by, vals: what they are ordered by"""
    terms = lambda k: ", ".join(r.choice(cols + vals) + r.choice(["", " DESC"]) for _ in range(k))
    over = r.choice(["", "ORDER BY " + terms(1), "ORDER BY " + r.choice(vals) + " DESC", "ORDER BY " + terms(2), "PARTITION BY " + r.choice(cols), "PARTITION BY %s ORDER BY %s" % (r.choice(cols), terms(1))])
    if "ORDER" in over and r.random() < 0.15:
        over += r.choice([" ROWS BETWEEN 1 PRECEDING AND CURRENT ROW", " ROWS UNBOUNDED PRECEDING", " GROUPS CURRENT ROW", " RANGE BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING"])
    x = r.choice(cols + vals)
    f = r.choice(["row_number()", "rank()", "dense_rank()", "ntile(%d)" % r.randint(2, 4), "lag(%s)" % x, "lead(%s)" % x, "first_value(%s)" % x, "last_value(%s)" % x, "count(*)", "sum(%s)" % r.choice(vals), "max(%s)" % x, "group_concat(%s)" % r.choice(cols),
                  "percent_rank()", "cume_dist()"])
    return "%s OVER (%s)" % (f, over)


def query(r):
    k = r.random()
    if k < 0.45:
        keys = r.choice([["n"], ["g"], ["n", "g"], ["g", "s"], ["s"]])
        a = r.choice(["count(*)", "sum(s)", "max(s)", "min(id)", "count(s)"])
        ws = [window(r, keys, [a]) for _ in range(r.choice([1, 1, 1, 2, 3]))]
        where = r.choice(["", "", " WHERE s > 1", " WHERE n <> 'x'"])
        return "SELECT %s, %s, %s FROM w%s GROUP BY %s%s%s" % (", ".join(keys), a, ", ".join(ws), where, ", ".join(keys), r.choice(["", "", " HAVING count(*) > 1"]), r.choice(["", "", " ORDER BY %s DESC" % a, " ORDER BY %s DESC" % keys[0], " ORDER BY 1", " ORDER BY %s LIMIT 3" % a]))
    if k < 0.8:
        ws = [window(r, ["g", "n"], ["s"]) for _ in range(r.choice([1, 1, 2, 3]))]
        return "SELECT %s, %s FROM w%s%s" % (r.choice(["id", "g, n", "s"]), ", ".join(ws), r.choice(["", "", " WHERE s > 1", " WHERE g = 'b'", " WHERE id < 30"]), r.choice(["", "", " ORDER BY s", " ORDER BY g DESC, n", " LIMIT 5"]))
    if k < 0.9:
        ws = [window(r, ["w.g", "w.n"], ["u.k", "w.s"]) for _ in range(r.choice([1, 2]))]
        return "SELECT w.id, u.k, %s FROM w JOIN u ON u.g = w.g" % ", ".join(ws)
    ws = [window(r, ["g"], ["c"]) for _ in range(r.choice([1, 2]))]
    return "SELECT g, c, %s FROM (SELECT g, count(*) AS c FROM w GROUP BY g%s)" % (", ".join(ws), r.choice(["", ", s", ", n"]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=200)
    ap.add_argument("--rows", type=int, default=60)
    ap.add_argument("--show", type=int, default=5)
    args = ap.parse_args()
    total = differ = order = 0
    for seed in range(args.seed, args.seed + args.rounds):
        r = random.Random(seed)
        pre = setup(r, args.rows)
        qs = [query(r) for _ in range(args.queries)]
        out = subprocess.run([args.bin, "--json"], input=";\n".join(pre + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        db = sqlite3.connect(":memory:")
        for s in pre:
            db.execute(s)
        if len(out) != len(pre) + len(qs):
            print("seed %d: %d answers for %d statements" % (seed, len(out), len(pre) + len(qs)))
            differ += 1
            continue
        for q, line in zip(qs, out[len(pre):]):
            total += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            if isinstance(want, str) and not got["ok"]:
                continue
            same = got["ok"] and not isinstance(want, str) and len(got["rows"]) == len(want)
            near = lambda a, b: a == b or (isinstance(a, float) and isinstance(b, float) and abs(a - b) < 1e-9)
            if same and all(near(a, b) for x, y in zip(got["rows"], want) for a, b in zip(x, y)):
                continue
            if same and sorted(map(str, got["rows"])) == sorted(map(str, want)):
                order += 1
                kind = "ORDER"
            else:
                differ += 1
                kind = "DIFF"
            if differ + order <= args.show:
                print("%s seed %d: %s;\n   %s\n   got  %s\n   want %s" % (kind, seed, "; ".join(s for s in pre if "INSERT" not in s), q, str(got.get("rows", got))[:600], str(want)[:600]))
    print("%d queries, %d in another order, %d differ" % (total, order, differ))
    return 1 if differ else 0


if __name__ == "__main__":
    sys.exit(main())
