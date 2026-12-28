#!/usr/bin/env python3
"""The best rows of groups by distance where some vectors are missing: GROUP
BY … ORDER BY min(distance) LIMIT, the first row of each partition of a
window, documents ordered by a subquery over their chunks; alone, joined with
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


def query(r, tops):
    d = "vec_distance_cosine(c.v, '%s')" % json.dumps(vec(r, r.choice(tops)))
    joined = r.random()
    item = "chunks c" if joined < 0.4 else r.choice(["chunks c JOIN docs d ON d.id = c.doc", "docs d JOIN chunks c ON c.doc = d.id"])
    key = "c.doc" if joined < 0.4 or r.random() < 0.6 else "d.id"
    some = r.choice(["", "", "", "c.pos < 3", "c.pos = 0", "c.id % 7 <> 1", "c.v IS NOT NULL", "c.doc > %d" % r.randint(1, 200)] + (["d.cat = 1", "d.cat < 3", "d.id < 60"] if "docs" in item else []))
    where = " WHERE " + some if some else ""
    n = r.choice([1, 3, 10, 40])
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
    if k < 0.7:
        return "SELECT count(*), sum(id), round(sum(x), 3) FROM (SELECT c.id, %s AS x, row_number() OVER (PARTITION BY %s ORDER BY %s%s) AS rn FROM %s%s) WHERE rn = 1" % (d, key, d, r.choice(["", " DESC", " NULLS LAST"]), item, where)
    if k < 0.85:
        sub = "(SELECT %s(%s) FROM chunks c WHERE c.doc = d.id%s)" % (r.choice(["min", "min", "avg", "max"]), d, " AND c.pos < 3" if r.random() < 0.3 else "")
        return "SELECT d.id, round(%s, 5) FROM docs d%s ORDER BY %s, d.id LIMIT %d" % (sub, r.choice(["", " WHERE d.cat = 2"]), sub, n)
    return "SELECT count(*), round(sum(m), 3) FROM (SELECT min(%s) AS m FROM %s%s GROUP BY %s)" % (d, item, where, key)


def same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) <= 3e-5 + 1e-6 * abs(a)
    return a == b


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
        docs, each = r.choice([(300, 6), (900, 5), (1200, 8)])
        tops = [vec(r) for _ in range(12)]
        missing, bare = r.choice([0, 0.001, 0.05]), r.choice([0, 0, 0.002, 0.02])
        s = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, cat INT)", "INSERT INTO docs VALUES " + ", ".join("(%d, %d)" % (i, i % 5) for i in range(1, docs + 1)),
             "CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, pos INT, v VECTOR(%d))" % DIMS]
        rows, i = [], 0
        for doc in range(1, docs + 1):
            none = r.random() < bare
            for pos in range(r.randint(0, 2 * each)):
                i += 1
                rows.append("(%d, %d, %d, %s)" % (i, doc, pos, "NULL" if none or r.random() < missing else "'%s'" % json.dumps(vec(r, tops[doc % 12]))))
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
            if g is not None and len(g) == len(want) and all(len(u) == len(v) and all(map(same, u, v)) for u, v in zip(g, want)): continue
            wrong += 1
            if wrong <= 5: print("seed %d: %s\n  minidb %s\n  sqlite %s" % (seed, x, line[:300], str(want)[:300]))
    print("%d queries, %d wrong" % (asked, wrong))
    return wrong != 0


if __name__ == "__main__":
    sys.exit(main())
