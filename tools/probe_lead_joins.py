#!/usr/bin/env python3
"""The first rows of each partition (row_number() … AS rn, WHERE rn = 1) in
their order with a LIMIT, joined with other tables or under other conditions:
the subquery gives only its first rows at first, and all of them if those are
too few (guess.c, pushlimit.c push_lead, wintop.c lead_rows). Random tables with
ties and NULLs, by numbers and by distances between vectors, against sqlite3.

    python3 tools/probe_lead_joins.py [--bin ./minidb] [--seed 1] [--rounds 12]
"""
import json
import math
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options(12)


def tables(r):
    docs, n, near = r.choice([30, 400, 2500]), r.choice([700, 3000, 6000]), r.choice([5, 40, 100000])
    r.ends = [", id"] if n > 4096 or "cold" in OPT.bin else ["", ", id", ", id"]  # (which of equal rows is the first is SQLite's choice in small tables only)
    num = lambda most: "NULL" if r.random() < 0.02 else str(r.randrange(most))
    vec = lambda: "NULL" if r.random() < 0.01 else "'[%s]'" % ",".join("%.2f" % r.gauss(0, 1) for _ in range(4))
    rows = lambda name, f, m: "INSERT INTO %s VALUES %s" % (name, ", ".join(f(i) for i in range(1, m + 1)))
    out = ["CREATE TABLE d (id INTEGER PRIMARY KEY, title TEXT, ten INT)", "CREATE TABLE c (id INTEGER PRIMARY KEY, doc INT, x INT, v VECTOR(4))", "CREATE TABLE t (doc INT, tag TEXT)", "CREATE TABLE q (id INTEGER PRIMARY KEY, v VECTOR(4))",
           rows("d", lambda i: "(%d, 'd%d', %d)" % (i, i % 9, i % r.choice([3, 50])), docs - docs // 10), rows("c", lambda i: "(%d, %s, %s, %s)" % (i, num(docs) if r.random() < 0.9 else r.randrange(5), num(near), vec()), n),
           rows("t", lambda i: "(%d, 't%d')" % (r.randrange(docs), r.randrange(4)), docs), rows("q", lambda i: "(%d, %s)" % (i, vec()), 4)]
    for x in ("INDEX c_d ON c (doc)", "INDEX c_x ON c (x)", "INDEX t_d ON t (doc)", "INDEX d_t ON d (ten)"):
        if r.random() < 0.3: out.append("CREATE " + x)
    return out


def query(r):
    far = r.random() < 0.5
    by = "vec_distance_cosine(v, '[%s]')" % ",".join("%.2f" % r.gauss(0, 1) for _ in range(4)) if far else r.choice(["x", "x", "x + 1", "-x"])
    desc = " DESC" if r.random() < 0.2 else ""
    over = "%s() OVER (PARTITION BY doc ORDER BY %s%s%s)" % (r.choice(["row_number", "row_number", "row_number", "rank"]), "s" if r.random() < 0.6 else "", "", "")
    inner = "SELECT id, doc, x, %s AS s FROM c%s" % (by, r.choice(["", "", " WHERE id > 40", " WHERE v IS NOT NULL", " WHERE x < 90"]))
    if "ORDER BY s" in over:
        over = over.replace("ORDER BY s", "ORDER BY s%s%s" % (desc, r.choice(r.ends)))
        sub = "SELECT %s, %s AS rn FROM (%s)" % (r.choice(["*", "*", "id, doc, s", "doc, s, x, id"]), over, inner)
    else:
        over = over.replace("ORDER BY ", "ORDER BY %s%s%s" % (by, desc, r.choice(r.ends)))
        sub = inner.replace(" AS s FROM", " AS s, %s AS rn FROM" % over)
    grouped = r.random() < 0.4
    if grouped:
        best = "%s(%s)" % ("max" if desc else "min", "s0" if r.random() < 0.3 else r.choice(["%s", "%s", "%s", "round(%s, 1)"]) % by)
        own = r.choice([" WHERE id > 40", "", "", " WHERE v IS NOT NULL"])
        own = "(SELECT id, doc, x, %s AS s0 FROM c%s)" % (by, own) if "s0" in best else "c" + own
        sub = "SELECT %s, doc, %s AS x, %s%s AS s FROM %s GROUP BY doc%s" % (r.choice(["max(id) AS id", "doc AS id"]), r.choice(["count(*)", "max(x)", "7"]), best, "" if r.random() < 0.8 else " + 1", own, r.choice(["", "", "", " HAVING count(*) > 1", " HAVING s < 0.9"]))
    keep = r.choice(["r.rn = 1", "r.rn = 1", "r.rn = 1", "r.rn <= 2", "rn < 3", "1 = rn"])
    conds = ([] if grouped else [keep]) + r.choice([[], [], ["r.s < 1.00037"], ["r.id % 2 = 0"], ["r.doc < 20"], ["r.s IS NOT NULL"]] + [["r.x > 3"]] * (2 * grouped))
    frm, shown = "r", ["r.id", "r.doc", "r.s"]
    k = r.random()
    if k < 0.5:
        frm = r.choice(["r JOIN d ON d.id = r.doc", "d JOIN r ON r.doc = d.id", "r LEFT JOIN d ON d.id = r.doc", "r, d"])
        if frm == "r, d": conds.append("d.id = r.doc")
        conds += r.choice([[], [], ["d.ten = 1"], ["d.title <> 'd3'"]])
        shown.append("d.title")
    elif k < 0.7:
        frm = "r JOIN t ON t.doc = r.doc" + r.choice(["", " AND t.tag = 't1'"])
        shown.append("t.tag")
    elif k < 0.8:
        conds.append("EXISTS (SELECT 1 FROM t WHERE t.doc = r.doc)")
    r.shuffle(conds)
    if not conds: conds = ["1"] if r.random() < 0.3 else []
    order = "%s%s, r.id%s" % (r.choice(["r.s", "r.s", "3"]), desc if r.random() < 0.95 else "", ", t.tag, t.rowid" if " t ON" in frm else "")
    q = "SELECT %s FROM %s%s ORDER BY %s LIMIT %d%s" % (", ".join(shown), frm, " WHERE " + " AND ".join(conds) if conds else "", order, r.choice([1, 3, 10, 40]), r.choice(["", "", "", " OFFSET 5"]))
    if r.random() < 0.5: return "WITH r AS (%s) %s" % (sub, q)
    return q.replace(" r ", " (%s) r " % sub, 1) if " r " in q.split("WHERE")[0].split("ORDER BY")[0] else q.replace("FROM r,", "FROM (%s) r," % sub)


def cosine(a, b):
    if a is None or b is None: return None
    a, b = json.loads(a), json.loads(b)
    n = math.sqrt(sum(x * x for x in a) * sum(y * y for y in b))
    return None if n == 0 else 1 - sum(x * y for x, y in zip(a, b)) / n


def main():
    total = bad = 0
    for seed in range(OPT.seed, OPT.seed + OPT.rounds):
        r = random.Random(seed)
        load, qs = tables(r), [query(r) for _ in range(50)]
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(load) + len(qs):
            print("seed %d: %d answers to %d statements" % (seed, len(out), len(load) + len(qs)))
            bad += 1
            continue
        db = sqlite3.connect(":memory:")
        db.create_function("vec_distance_cosine", 2, cosine, deterministic=True)
        for s in load: db.execute(s)
        same = lambda a, b: a == b or (isinstance(a, float) and isinstance(b, (int, float)) and abs(a - b) < 1e-5)
        for q, line in zip(qs, out[len(load):]):
            total += 1
            a = json.loads(line)
            got, want = a.get("rows"), [list(x) for x in db.execute(q)]
            if got is None or len(got) != len(want) or not all(len(x) == len(y) and all(map(same, x, y)) for x, y in zip(got, want)):
                bad += 1
                if bad <= 4: print("seed %d: %s;\n   got  %s\n   want %s" % (seed, q, str(got or a)[:300], str(want)[:300]))
    print("%d queries, %d differ" % (total, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
