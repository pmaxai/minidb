#!/usr/bin/env python3
"""Searches by a vector among the rows of a condition with an index on its
column, from a few rows to nearly all (ixpick.c, vecscan.c scan_vec_wide,
vecnear.c): the nearest rows, those under a distance, counts, groups, min(),
scores, per row of another table. After some searches the vectors are
clustered (vclusters.c), and conditions get copies of their columns, so each
statement comes again and again. Each has to answer as the same one with
the distance d written max(d, d), which nothing recognises, on a table
without indexes. Exit 1 on a wrong answer.

    python3 tools/probe_vec_ranges.py [--bin ./minidb] [--seed 1] [--rounds 3] [--queries 60] [--rows 9000]
"""
import argparse
import json
import os
import random
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def condition(r):
    a, b = sorted(r.randint(0, 1000) for _ in range(2))
    return r.choice(["day >= %d" % r.choice([5, 100, 500, 900, 980]), "day BETWEEN %d AND %d" % (a, b), "day < %d" % r.choice([3, 60, 700, 995]), "id > %d" % r.choice([10, 3000, 8000]), "id BETWEEN %d AND %d" % (a, a + b * 6),
                     "kind = %d" % r.randint(0, 9), "kind IN (1, 2, 3, 5, 7)", "kind > 2", "kind <> 3", "src = 's%d'" % r.randint(0, 4), "src LIKE 's1%%%d'" % r.randint(0, 9), "src LIKE '%%%d'" % r.randint(0, 9), "length(src) > 2", "flag",
                     "NOT flag", "day IS NOT NULL", "day > (SELECT %d)" % a, "(kind = 1 OR day > %d)" % a, "id IN (SELECT pid FROM picks WHERE w = %d)" % r.randint(0, 2), "id NOT IN (SELECT pid FROM picks WHERE w = %d)" % r.randint(0, 2), "round(day / 7.0) > %d" % r.choice([3, 60, 140])])


def query(r):
    metric = r.choice(["cosine", "cosine", "cosine", "l2"])
    each = r.random() < 0.2
    q = "q.v" if each else "(SELECT v FROM qs WHERE id = %d)" % r.randint(1, 30)
    d = "vec_distance_%s(t.v, %s)" % (metric, q)
    w = [condition(r) for _ in range(r.choice([1, 1, 2, 2, 3]))]
    near = "%s < %s" % (d, r.choice(["0.1", "0.4", "0.9"] if metric == "cosine" else ["1", "2.5", "4"]))
    if r.random() < 0.25:  # (BETWEEN: a cap with a lower end, of the distance or of a score)
        lo, hi = sorted(r.sample([0, 0.05, 0.1, 0.4, 0.9] if metric == "cosine" else [0, 0.8, 1, 2.5, 4], 2))
        near = r.choice(["%s BETWEEN %s AND %s" % (d, lo, hi), "1 - %s BETWEEN %s AND %s" % (d, 1 - hi, 1 - lo), "%s NOT BETWEEN %s AND 9" % (d, hi), "%s BETWEEN %s AND %s" % (d, hi, lo)])
    k = r.random()
    if k < 0.2:
        w.append(near)
    r.shuffle(w)
    where = " AND ".join(w)
    if each and r.random() < 0.5:
        near += r.choice(["", "", " AND EXISTS (SELECT 1 FROM picks p WHERE p.pid = t.id)"])
        one = "%sEXISTS (SELECT 1 FROM t WHERE %s AND %s)" % (r.choice(["", "NOT "]), where, near)
        return "SELECT q.id FROM qs q WHERE %s ORDER BY q.id" % re.sub(r"\b(day|kind|src|flag)\b", r"t.\1", re.sub(r"(?<![.\w])id\b", "t.id", one))
    if each:
        one = r.choice(["SELECT t.id FROM t WHERE %s ORDER BY %s, t.id LIMIT 1" % (where, d), "SELECT min(%s) FROM t WHERE %s" % (d, where), "SELECT count(*) FROM t WHERE %s AND %s" % (where, near)])
        return "SELECT q.id, (%s) FROM qs q WHERE q.id <= %d ORDER BY q.id" % (re.sub(r"\b(day|kind|src|flag)\b", r"t.\1", re.sub(r"(?<![.\w])id\b", "t.id", one)), r.choice([5, 30]))
    k = r.random()
    if k < 0.45:
        return "SELECT id FROM t WHERE %s ORDER BY %s, id LIMIT %d%s" % (where, d, r.choice([1, 3, 10, 40]), r.choice(["", "", " OFFSET 5"]))
    if k < 0.55:
        return "SELECT id, %s FROM t WHERE %s ORDER BY 2 DESC, id LIMIT 5" % (r.choice(["1 - %s", "0 - %s", "1.0 / (1.0 + %s)"]) % d, where)
    if k < 0.65:
        return "SELECT count(*), min(id), sum(day) FROM t WHERE %s AND %s" % (where, near)
    if k < 0.75:
        return "SELECT id FROM t WHERE %s AND %s ORDER BY %s LIMIT 7" % (where, near, r.choice(["id", "id DESC", "day, id"]))
    if k < 0.85:
        return "SELECT min(%s), max(1 - %s) FROM t WHERE %s" % (d, d, where)
    if k < 0.93:
        return "SELECT kind, min(%s) FROM t WHERE %s GROUP BY kind ORDER BY 2, 1 LIMIT 4" % (d, where)
    return "SELECT kind, count(*) FROM t WHERE %s AND %s GROUP BY kind ORDER BY 1" % (where, near)


def plain(q):
    """q with each distance d as max(d, d), of the table without indexes"""
    out, i = "", 0
    for m in re.finditer(r"vec_distance_\w+\(", q):
        if m.start() < i:
            continue
        depth, j = 1, m.end()
        while depth:
            depth += {"(": 1, ")": -1}.get(q[j], 0)
            j += 1
        d = q[m.start():j]
        out += q[i:m.start()] + "max(%s, %s)" % (d, d)
        i = j
    return (out + q[i:]).replace("FROM t WHERE", "FROM u t WHERE")


def setup(r, n):
    centers = [[r.gauss(0, 1) for _ in range(8)] for _ in range(20)]
    vec = lambda: "[" + ",".join("%.3f" % (c + r.gauss(0, 0.4)) for c in r.choice(centers)) + "]"
    odd = r.random() < 0.4
    rows = []
    for i in range(1, n + 1):
        v = "NULL" if odd and r.random() < 0.01 else "'%s'" % (vec() if not odd or r.random() < 0.98 else "[0,0,0,0,0,0,0,0]")
        day = r.choice(["NULL", "'x'", "%d.5" % r.randint(0, 999)]) if odd and r.random() < 0.02 else str(r.randint(0, 999))
        rows.append("(%d,%s,%d,'s%d',%d,%s)" % (i, day, r.randint(0, 9), r.randint(0, 199), r.random() < 0.3, v))
    load = ["CREATE TABLE u (id INTEGER PRIMARY KEY, day INT, kind INT, src TEXT, flag INT, v VECTOR(8))"]
    load += ["INSERT INTO u VALUES " + ",".join(rows[i:i + 1000]) for i in range(0, n, 1000)]
    load += ["CREATE TABLE t (id INTEGER PRIMARY KEY, day INT, kind INT, src TEXT, flag INT, v VECTOR(8))", "INSERT INTO t SELECT * FROM u", "CREATE TABLE picks (pid INT, w INT)",
             "INSERT INTO picks SELECT id * 3, id % 3 FROM u WHERE id < 2400", "CREATE TABLE qs (id INTEGER PRIMARY KEY, v VECTOR(8))", "INSERT INTO qs VALUES " + ",".join("(%d,'%s')" % (i, vec()) for i in range(1, 31))]
    load += [x for x in ["CREATE INDEX t_day ON t (day)", "CREATE INDEX t_kind ON t (kind, day)", "CREATE INDEX t_src ON t (src)", "CREATE INDEX t_flag ON t (flag)"] if r.random() < 0.7]
    if r.random() < 0.3:
        load += ["CREATE VECTOR INDEX tv ON t(v) METRIC cosine", "PRAGMA vector_recall = 1"]
    return load + ["SELECT id FROM t ORDER BY vec_distance_%s(v, (SELECT v FROM qs WHERE id = %d)) LIMIT 5" % (m, i % 30 + 1) for i in range(40) for m in ("cosine", "l2")]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=9000)
    a = ap.parse_args()
    total = wrong = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load, qs = setup(r, a.rows), [query(r) for _ in range(a.queries)]
        stmts = load + [x for q in qs for x in [plain(q)] + [q] * 3]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(stmts) + ";\n", capture_output=True, text=True).stdout.splitlines()
        for i, s in enumerate(load):
            if i < len(out) and not out[i].startswith('{"ok": true'):
                sys.exit("%s: %s" % (s[:100], out[i][:300]))
        out = out[len(load):]
        for i, q in enumerate(qs):
            total += 1
            got = out[4 * i:4 * i + 4]
            rows = [json.loads(x).get("rows", x[:200]) for x in got]
            if len(rows) == 4 and rows[1] == rows[0] and rows[2] == rows[0] and rows[3] == rows[0] and isinstance(rows[0], list):
                continue
            wrong += 1
            if wrong < 6:
                at = next((j for j in range(1, len(rows)) if rows[j] != rows[0]), 0)
                print("WRONG seed %d, time %d: %s\n  plain  %s\n  minidb %s\n  %s" % (seed, at, q, str(rows[:1])[:400], str(rows[at:at + 1])[:400], [s for s in load if "INDEX" in s]))
    print("%d queries, %d wrong" % (total, wrong))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
