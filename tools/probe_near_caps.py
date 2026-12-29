#!/usr/bin/env python3
"""The nearest pairs of a few vectors and all of another table ("related
documents": ORDER BY a distance between two columns, or the best one per group,
with a LIMIT), which are first asked for below a guessed distance (nearcap.c).
Random tables with NULLs, vectors without a direction and repeated ones, other
joins and conditions, against sqlite3.

    python3 tools/probe_near_caps.py [--bin ./minidb] [--seed 1] [--rounds 12]
"""
import functools
import json
import math
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options(12)


@functools.lru_cache(maxsize=None)
def parsed(v):
    x = json.loads(v)
    return x, math.sqrt(math.sumprod(x, x))


def cosine(a, b):
    if a is None or b is None: return None
    (a, m), (b, n) = parsed(a), parsed(b)
    return None if m * n == 0 else 1 - math.sumprod(a, b) / (m * n)


def euclid(a, b):
    return None if a is None or b is None else math.dist(parsed(a)[0], parsed(b)[0])


def tables(r):
    docs, n, dims = r.choice([20, 200, 700, 2000]), r.choice([200, 6000, 6000, 6000, 6000]), r.choice([3, 8, 24])
    bad, zero = r.choice([0, 0, 0.01, 0.3]), r.choice([0, 0, 0.005])
    centre = [[r.gauss(0, 1) for _ in range(dims)] for _ in range(r.choice([1, 20, 200]))]
    spread, seen, alike = r.choice([0.02, 0.3, 2]), [], r.random() < 0.5  # (alike: the rows of a document have a common centre)

    def vec(doc=None):
        k = r.random()
        if k < bad: return "NULL"
        if k < bad + zero: return "'[%s]'" % ",".join("0" * dims)
        if seen and k > 0.98: return r.choice(seen)
        c = r.choice(centre) if doc is None else centre[doc % len(centre)]
        seen.append("'[%s]'" % ",".join("%.5f" % r.gauss(x, spread) for x in c))
        return seen[-1]

    def chunk(i):
        doc = r.randrange(docs)
        return "(%d, %s, %d, %s)" % (i, doc if r.random() < 0.98 else "NULL", r.randrange(100), vec(doc if alike else None))

    rows = lambda name, f, m: "INSERT INTO %s VALUES %s" % (name, ", ".join(f(i) for i in range(1, m + 1)))
    out = ["CREATE TABLE d (id INTEGER PRIMARY KEY, title TEXT, ten INT)", "CREATE TABLE c (id INTEGER PRIMARY KEY, doc INT, x INT, v VECTOR(%d))" % dims, "CREATE TABLE t (doc INT, tag TEXT)",
           "CREATE TABLE q (id INTEGER PRIMARY KEY, doc INT, v VECTOR(%d))" % dims,
           rows("d", lambda i: "(%d, 'd%d', %d)" % (i, i % 9, i % 5), docs - docs // 10), rows("c", chunk, n),
           rows("t", lambda i: "(%d, 't%d')" % (r.randrange(docs), r.randrange(4)), docs), rows("q", lambda i: "(%d, %d, %s)" % (i, i % 3, vec()), 40)]
    for x in ("INDEX c_d ON c (doc)", "INDEX c_x ON c (x)", "INDEX t_d ON t (doc)"):
        if r.random() < 0.4: out.append("CREATE " + x)
    return out


def query(r):
    small = r.choice(["c", "c", "q"])
    far = r.choice(["cosine", "cosine", "l2"])
    dist = "vec_distance_%s(%s)" % (far, r.choice(["a.v, b.v", "b.v, a.v"]))
    turned = r.random() < 0.25
    s = r.choice(["1 - %s", "-%s", "1.0 - %s"]) % dist if turned else r.choice(["%s", "%s", "%s", "%s", "%s", "%s", "%s + 1", "round(%s, 3)"]) % dist
    conds = [r.choice(["a.doc = %d" % r.randrange(20), "a.doc = 1", "a.id = %d" % r.randrange(1, 40), "a.id IN (3, 9, 27)", "a.id < %d" % r.choice([1, 5, 30, 60, 90]), "a.id BETWEEN 7 AND 12"])]
    conds += r.choice([[], ["a.id <> b.id"], ["b.doc <> a.doc"], ["b.doc <> 1"], ["b.id > a.id"], ["b.x < 50"], ["b.x = 7"], ["b.v IS NOT NULL"], ["b.x < 90", "b.doc IS NOT a.doc"], ["%s < %s" % (dist, r.choice(["0.02", "0.3", "0.9"]))], ["%s > 0.1" % dist], ["b.x < a.id * 9"]])
    k, frm, extra = r.random(), r.choice(["%s a, c b", "c b, %s a", "%s a JOIN c b", "%s a CROSS JOIN c b", "%s a CROSS JOIN c b", "%s a LEFT JOIN c b ON b.x < 60"]) % small, []
    if k < 0.3:
        frm += r.choice([" JOIN d ON d.id = b.doc", " LEFT JOIN d ON d.id = b.doc"])
        extra = ["d.title"]
        conds += r.choice([[], ["d.ten = 1"], ["d.title <> 'd3'"]])
    elif k < 0.4:
        frm += " JOIN t ON t.doc = b.doc" + r.choice(["", " AND t.tag = 't1'"])
        extra = ["t.tag"]
    elif k < 0.5:
        conds.append(r.choice(["EXISTS (SELECT 1 FROM t WHERE t.doc = b.doc AND t.tag = 't2')", "b.doc IN (SELECT id FROM d WHERE ten = 2)", "b.x > (SELECT min(x) FROM c)"]))
    r.shuffle(conds)
    limit = " LIMIT %d%s" % (r.choice([0, 1, 5, 10, 10, 60, 3000]), r.choice(["", "", "", " OFFSET 3", " OFFSET 100"]))
    way = " DESC" if turned != (r.random() < 0.06) else ""
    where = " WHERE " + " AND ".join(conds)
    ends = r.choice(["", " NULLS LAST", " NULLS FIRST"]) if r.random() < 0.1 else ""
    if r.random() < 0.2 and not turned:  # the first of each (which of equally near ones is left open)
        part, n = r.choice(["a.id", "a.id", "a.id", "a.doc", "a.id, a.doc"]), r.choice([1, 3, 10])
        return "SELECT x, s, rn FROM (SELECT %s AS x, %s AS s, %s() OVER (PARTITION BY %s ORDER BY %s%s) AS rn FROM %s%s) WHERE rn <= %d ORDER BY x, rn, s" % (
            "a.id" if part[:4] == "a.id" else "a.doc", s if part[:4] == "a.id" else "0", r.choice(["row_number", "row_number", "row_number", "rank"]) if part[:4] == "a.id" else "row_number", part, s, r.choice(["", "", "", " DESC", " NULLS LAST"]), frm, where, n)
    if r.random() < 0.5:  # pairs
        shown = ["a.id", "b.id", s + " AS s"] + extra
        q = "SELECT %s%s FROM %s%s ORDER BY s%s%s, a.id, b.id%s%s" % ("DISTINCT " if r.random() < 0.05 else "", ", ".join(shown), frm, where, way, ends, ", t.rowid" if " t ON" in frm else "", limit)
        if "DISTINCT" in q: q = q.replace(", t.rowid", ", t.tag")
    else:
        g = r.choice(["b.doc", "b.doc", "b.doc", "b.x", "a.id", "a.id, b.doc"] + (["d.id"] if " d ON" in frm else []))
        best = "%s(%s)" % ("max" if turned != (r.random() < 0.05) else "min", s)
        more = r.choice([[], [], [], [], [], ["count(*)"], ["avg(b.x)"]])
        having = r.choice(["", "", "", "", " HAVING count(*) > 1", " HAVING s IS NOT NULL", " HAVING s < 0.5", " HAVING s > 0.05"])
        q = "SELECT %s FROM %s%s GROUP BY %s%s ORDER BY s%s%s, %s%s" % (", ".join([g, best + " AS s"] + more), frm, where, g, having, way, ends, g, limit)
    k = r.random()
    if k < 0.1: return "SELECT count(*), max(s) FROM (%s)" % q
    if k < 0.15: return "WITH w AS (%s) SELECT * FROM w" % q
    return q


def main():
    total = bad = close = 0
    for seed in range(OPT.seed, OPT.seed + OPT.rounds):
        r = random.Random(seed)
        load, qs = tables(r), [query(r) for _ in range(60)]
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(load) + len(qs):
            print("seed %d: %d answers to %d statements" % (seed, len(out), len(load) + len(qs)))
            bad += 1
            continue
        db = sqlite3.connect(":memory:")
        db.create_function("vec_distance_cosine", 2, cosine, deterministic=True)
        db.create_function("vec_distance_l2", 2, euclid, deterministic=True)
        for s in load: db.execute(s)
        for q, line in zip(qs, out[len(load):]):
            far = 1.1e-3 if "round(" in q else 2e-5
            same = lambda a, b: a == b or (isinstance(a, float) and isinstance(b, (int, float)) and abs(a - b) < far)
            total += 1
            a = json.loads(line)
            got, want = a.get("rows"), [list(x) for x in db.execute(q)]
            if got is None or len(got) != len(want) or not all(len(x) == len(y) and all(map(same, x, y)) for x, y in zip(got, want)):
                at = min((i for x in want for i, v in enumerate(x) if isinstance(v, float)), default=0)
                score = lambda rows: [x[at] for x in rows]
                if got and len(got) == len(want) and all(map(same, score(got), score(want))):  # (scores alike but for their rounding: two rows may change places)
                    close += 1
                    continue
                bad += 1
                if bad <= 4: print("seed %d: %s;\n   got  %s\n   want %s" % (seed, q, str(got or a)[:300], str(want)[:300]))
    print("%d queries, %d differ%s" % (total, bad, " (%d by the order of scores that are almost the same)" % close if close else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
