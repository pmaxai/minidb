#!/usr/bin/env python3
"""The best rows of groups by distance where some vectors are missing: GROUP
BY … ORDER BY min(distance) LIMIT, also with HAVING, thresholds and other
aggregates beside it (groupbest.c), the nearest rows of a few groups (groupcap.c), the first row of each partition of a window, documents ordered by a subquery over their chunks; alone, joined with
a table of documents before or after, and with conditions; whole documents
without vectors, too. Against sqlite3 with the distance written in Python.

  tools/probe_vec_groups.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse, json, math, random, sqlite3, subprocess, sys

DIMS = 6


def cosine(a, b):
    if a is None or b is None: return None
    a, b = json.loads(a), json.loads(b)
    d = math.sqrt(sum(x * x for x in a)) * math.sqrt(sum(x * x for x in b))
    return None if d == 0 else 1 - sum(x * y for x, y in zip(a, b)) / d


def vec(r, near=None):
    v = [r.gauss(0, 1) for _ in range(DIMS)] if near is None else [x + r.gauss(0, 0.3) for x in near]
    return [round(x, 3) + 0.0005 for x in v]


def thresholds(r, d, item, where):
    """Groups with bounds on their best distance, and with other aggregates."""
    down = r.random() < 0.3
    best = r.choice(["max(1 - %s)", "-min(%s)", "max(0.5 - %s) * 2"] if down else ["min(%s)", "min(%s)", "min(%s)", "min(%s) + 1", "min(%s * 2)", "min(round(%s, 1))", "min(round(%s, 1))"]) % d
    at = (lambda x: "%.4f" % (1 - x if best.startswith("max(1") else -x if down and best[0] == "-" else 2 * (0.5 - x) if down else x + 1 if "+ 1" in best else 2 * x if "* 2)" in best else x))(r.choice([0.02137, 0.1537, 0.4537, 0.8137, 1.2037]))
    lt, gt = (">", "<") if down else ("<", ">")
    key = r.choice(["c.doc", "c.doc", "c.doc", "c.pos", "c.doc, c.pos % 2", "c.doc % 50", "c.doc + 0"] + (["d.id", "d.id", "d.id, d.cat", "d.cat"] if "docs" in item else []))
    others = r.choice([[], ["count(*)"], ["count(*)", "avg(c.pos)"], ["sum(c.id)"], ["round(avg(%s), 7)" % d], ["max(c.pos)"], ["count(c.v)"], ["c.id"], ["group_concat(c.pos)"]])
    test = ["best %s %s" % (lt, at)] * 3 + ["%s > best" % at if not down else "%s < best" % at, "%s %s= %s" % (best, lt, at), "best %s %s" % (gt, at), "best %s %s AND count(*) > 2" % (lt, at), "count(*) > 3", "best %s %s OR count(*) > 9" % (lt, at), "best BETWEEN 0.1 AND 0.7",
            "best IS NOT NULL", "best %s %s AND %s < 90" % (lt, at, key.split(",")[0]), "NOT best %s %s" % (gt, at), "best %s %s AND best %s 0.1" % (lt, at, gt)]
    having, outer = r.choice([" HAVING " + r.choice(test), " HAVING " + r.choice(test), ""]), ""
    if r.random() < 0.2: having, outer = "", " WHERE " + r.choice(test[:4] + ["best IS NOT NULL"])
    way = r.choice(["", " DESC"])
    order = r.choice(["best%s%s" % (r.choice(["", "", "", " DESC"]) if r.random() < 0.2 else " DESC" if down else "", r.choice(["", "", "", " NULLS LAST", " NULLS FIRST"]))] * 5 + [key.split(", ")[0], "count(*) DESC"]) + r.choice(["", "", ", count(*) DESC"]) + "".join(", " + k + way for k in key.split(", "))
    limit = r.choice([" LIMIT 3", " LIMIT 1", " LIMIT 5", " LIMIT 10", " LIMIT 10", " LIMIT 40", " LIMIT 10 OFFSET 5"])
    names = ["k%d" % i for i in range(len(key.split(", ")))]
    q = "SELECT %s, %s AS best%s FROM %s%s GROUP BY %s%s" % (", ".join("%s AS %s" % x for x in zip(key.split(", "), names)), best, "".join(", " + o for o in others), item, where, key, having)
    if outer:
        return "SELECT * FROM (%s)%s ORDER BY %s, %s%s" % (q, outer, order.split(",")[0] if order.startswith("best") else "best", ", ".join(names), limit)
    return q + " ORDER BY " + order + limit


def few(r, d):
    """The nearest rows of each of a few groups (groupcap.c)."""
    item = r.choice(["chunks c"] + ["chunks c JOIN docs d ON d.id = c.doc"] * 2 + ["docs d JOIN chunks c ON c.doc = d.id", "docs d, chunks c", "chunks c LEFT JOIN docs d ON d.id = c.doc"])
    key = r.choice(["c.pos", "c.kind"] if item == "chunks c" else ["d.cat", "d.lang", "d.lang", "c.kind", "d.rare"])
    some = [r.choice(["c.pos < 3", "c.id % 7 <> 1", "c.v IS NOT NULL", "c.doc > %d" % r.randint(1, 200), "c.kind <> 'x'"] + (["d.cat < 3", "d.lang <> 'de'", "d.id < 600", "d.cat IN (SELECT cat FROM docs WHERE id < 3)", "d.lang IS NOT NULL"] if "docs" in item else []))] if r.random() < 0.5 else []
    if item == "docs d, chunks c": some.append("c.doc = d.id")
    where = " WHERE " + " AND ".join(some) if some else ""
    if r.random() < 0.55:
        best, way = r.choice([("min(%s)", ""), ("min(%s)", ""), ("max(1 - %s)", " DESC"), ("min(round(%s, 1))", ""), ("min(%s) + 1", "")])
        best = best % d
        more = r.choice(["", "", ", c.id", ", count(*)", ", max(c.pos)"]) if "round" not in best else ""
        order = r.choice(["", " ORDER BY 1", " ORDER BY 1 DESC", " ORDER BY best%s, 1" % way, " ORDER BY best%s, 1" % way, " ORDER BY -best, 1"])
        tail = r.choice(["", " LIMIT 3", " LIMIT 10", " LIMIT 60", " LIMIT 4 OFFSET 2"]) if order else ""
        return "SELECT %s, %s AS best%s FROM %s%s GROUP BY %s%s%s%s" % (key, best, more, item, where, key, r.choice(["", "", "", " HAVING best > 0.05", " HAVING count(*) > 5"]), order or " ORDER BY 1", tail)
    score, way = r.choice([(d, ""), (d, ""), ("1 - " + d, " DESC"), (d, " NULLS LAST"), (d, " DESC")])
    return "SELECT * FROM (SELECT c.id, %s AS g, round(%s, 5) AS x, %s OVER (PARTITION BY %s ORDER BY %s%s%s) AS rn FROM %s%s) WHERE rn <= %d ORDER BY %s%s" % (
        key, score, *((f := r.choice(["row_number()", "row_number()", "row_number()", "rank()"])), key, score, way, ", c.id" if f[0] == "r" and f[1] == "o" else "")[:5], item, where, r.choice([1, 1, 2, 5]),
        r.choice(["g, rn, id", "x%s, id" % way, "id"]), r.choice(["", "", " LIMIT 10", " LIMIT 40"]))


def query(r, tops):
    if r.random() < 0.3: return few(r, "vec_distance_cosine(c.v, '%s')" % json.dumps(vec(r, r.choice(tops))))
    d = "vec_distance_cosine(c.v, '%s')" % json.dumps(vec(r, r.choice(tops)))
    joined = r.random()
    item = "chunks c" if joined < 0.4 else r.choice(["chunks c JOIN docs d ON d.id = c.doc", "docs d JOIN chunks c ON c.doc = d.id"])
    key = "c.doc" if joined < 0.4 or r.random() < 0.6 else "d.id"
    some = r.choice(["", "", "", "c.pos < 3", "c.pos = 0", "c.id % 7 <> 1", "c.v IS NOT NULL", "c.doc > %d" % r.randint(1, 200)] + (["d.cat = 1", "d.cat < 3", "d.id < 60"] if "docs" in item else []))
    where = " WHERE " + some if some else ""
    n = r.choice([1, 3, 10, 40])
    if r.random() < 0.35: return thresholds(r, d, item, where)
    k = r.random()
    if k < 0.3:
        more = r.choice(["", "", ", c.id", ", count(*)" if r.random() < 0.3 else ""])
        return "SELECT %s, round(min(%s), 5) AS best%s FROM %s%s GROUP BY %s ORDER BY min(%s), %s LIMIT %d" % (key, d, more, item, where, key, d, key, n)
    if k < 0.4:  # a score with many ties: the round must not end among them
        e = r.choice(["round(%s, 1)", "1 - round(%s, 1)", "round(%s, 2) * 2", "round(1 - %s, 1)"]) % d
        best, order = ("max", " DESC" + r.choice(["", " NULLS FIRST"])) if "1 - " in e else ("min", r.choice(["", " NULLS LAST"]))
        return "SELECT %s, %s(%s) AS k FROM %s%s GROUP BY %s ORDER BY k%s, %s LIMIT %d" % (key, best, e, item, where, key, order, key, n)
    if k < 0.45:
        return "SELECT %s, round(max(1 - %s), 5) AS s FROM %s%s GROUP BY %s ORDER BY max(1 - %s) DESC, %s LIMIT %d" % (key, d, item, where, key, d, key, n)
    if k < 0.6:
        by = r.choice(["x, id", "id", "id DESC"])
        return "SELECT id, doc, round(x, 5) FROM (SELECT c.id, c.doc AS doc, %s AS x, row_number() OVER (PARTITION BY %s ORDER BY %s%s) AS rn FROM %s%s) WHERE rn %s ORDER BY %s LIMIT %d" % (
            d, key, d, r.choice(["", " DESC"]), item, where, r.choice(["= 1", "= 1", "<= 2"]), by, n)
    if k < 0.66:
        return "SELECT count(*), sum(id), sum(x) FROM (SELECT c.id, %s AS x, row_number() OVER (PARTITION BY %s ORDER BY %s%s) AS rn FROM %s%s) WHERE rn = 1" % (d, key, d, r.choice(["", " DESC", " NULLS LAST"]), item, where)
    if k < 0.85:
        best = r.choice(["min(%s)", "min(%s)", "min(%s)", "avg(%s)", "max(%s)", "max(1 - %s)", "1 - min(%s)", "min(round(%s, 1))"]) % d
        sub = "(SELECT %s FROM chunks c WHERE c.doc = %s%s)" % (best, r.choice(["d.id", "d.id", "d.ref"]), r.choice(["", "", " AND c.pos < 3", " AND c.v IS NOT NULL", " AND c.pos = 2", " AND c.doc % 3 = 1"]))
        way = r.choice(["", "", "", " NULLS LAST", " DESC", " DESC", " DESC NULLS FIRST"]) if "1 - " not in best else r.choice([" DESC", " DESC", " DESC NULLS FIRST", ""])
        if r.random() < 0.3:  # the first by the distance itself: NULL where one of them has none
            up = r.random() < 0.7
            way = r.choice(["", "", " NULLS LAST"]) if up else " DESC"
            sub = "(SELECT %s FROM chunks c WHERE c.doc = d.id%s ORDER BY 1%s LIMIT 1)" % (
                d if up else "1 - " + d, r.choice(["", " AND c.v IS NOT NULL", " AND c.v IS NOT NULL", " AND c.pos < 3"]), r.choice(["", "", " NULLS LAST"]) if up else " DESC")
        if r.random() < 0.2:  # the nearest of a document's own chunks to those of another one
            way = r.choice([" DESC", " NULLS LAST", ""])
            f = d[:d.index("(")]
            sub = "(SELECT %s FROM chunks a%s c.doc = d.id AND a.doc = %d%s)" % (("max(1 - %s(a.v, c.v))" if way == " DESC" else "min(%s(c.v, a.v))") % f, r.choice([", chunks c WHERE", " JOIN chunks c ON"]), r.randrange(1, 60), r.choice(["", " AND c.pos < 3", " AND a.v IS NOT NULL", " AND c.id <> a.id"]))
        where = r.choice(["", "", " WHERE d.cat = 2", " WHERE d.id > 200", " WHERE d.ref IS NOT NULL"])
        if r.random() < 0.3: return "SELECT d.id, d.cat, %s AS s FROM docs d%s ORDER BY s%s, d.cat, d.id LIMIT %d OFFSET %d" % (sub, where, way, n, r.choice([0, 3, 20]))
        return "SELECT d.id, round(%s, 5) FROM docs d%s ORDER BY %s%s, d.id LIMIT %d" % (sub, where, sub, way, n)
    return "SELECT count(*), sum(m) FROM (SELECT min(%s) AS m FROM %s%s GROUP BY %s)" % (d, item, where, key)


def same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) <= 3e-5 + 1e-6 * abs(a)
    return a == b


def alike(g, want):
    """Row by row; two neighbours whose distances are the same as 32-bit numbers have them may change places."""
    row = lambda u, v: len(u) == len(v) and all(map(same, u, v))
    if len(g) != len(want): return False
    left = list(want)
    for u in g:
        at = next((i for i, v in enumerate(left[:2]) if row(u, v)), None)
        if at is None or (at and not all(isinstance(x, float) and abs(x - y) < 2e-7 for x, y in zip(left[0], left[1]) if isinstance(x, float))) or (at and not any(isinstance(x, float) for x in left[0])): return False
        left.pop(at)
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--queries", type=int, default=60)
    a = ap.parse_args()
    asked = wrong = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        docs, each = r.choice([(300, 6), (900, 5), (1000, 8), (1200, 8), (4600, 2)])
        lost = r.choice([0, 0, 0.01])
        tops = [vec(r) for _ in range(12)]
        missing, bare = r.choice([0, 0.001, 0.05]), r.choice([0, 0, 0.002, 0.02])
        odd = r.choice([0, 0, 0.01])
        lang = lambda i: "NULL" if r.random() < odd else "'%s'" % ("fr" if i % 12 == 5 else r.choice(["de", "en", "en"]))
        s = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, cat INT, ref INT, lang TEXT, rare INT)", "INSERT INTO docs VALUES " + ", ".join("(%d, %d, %s, %s, %d)" % (i, i % 5, "NULL" if r.random() < lost else r.randrange(docs), lang(i), r.random() < 0.01) for i in range(1, docs + 1)),
             "CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, pos INT, v VECTOR(%d), kind TEXT)" % DIMS]
        rows, i = [], 0
        for doc in range(1, docs + 1):
            none = r.random() < bare
            for pos in range(r.randint(0, 2 * each)):
                i += 1
                rows.append("(%d, %d, %d, %s, '%s')" % (i, doc, pos, "NULL" if none or r.random() < missing else "'%s'" % json.dumps(vec(r, tops[doc % 12])), r.choice("abcx")))
        s += ["INSERT INTO chunks VALUES " + ", ".join(rows[k:k + 500]) for k in range(0, len(rows), 500)]
        if r.random() < 0.7: s.append("CREATE INDEX cd ON chunks (doc, pos)")
        own = ["CREATE VECTOR INDEX cv ON chunks (v) METRIC cosine", "PRAGMA vector_recall = 1"] if r.random() < 0.6 else []
        qs = [query(r, tops) for _ in range(a.queries)]
        db = sqlite3.connect(":memory:")
        db.create_function("vec_distance_cosine", 2, cosine, deterministic=True)
        for x in s: db.execute(x)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(s + own + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(s) + len(own):]
        if len(out) != len(qs):
            print("seed %d: %d answers for %d queries" % (seed, len(out), len(qs)))
            wrong += 1
        for x, line in zip(qs, out):
            asked += 1
            want = [list(w) for w in db.execute(x)]
            g = json.loads(line).get("rows")
            if g is not None and alike(g, want): continue
            wrong += 1
            if wrong <= 5: print("seed %d: %s\n  minidb %s\n  sqlite %s" % (seed, x, line[:300], str(want)[:300]))
    print("%d queries, %d wrong" % (asked, wrong))
    return wrong != 0


if __name__ == "__main__":
    sys.exit(main())
