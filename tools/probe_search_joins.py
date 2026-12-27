#!/usr/bin/env python3
"""Searches over joins (jointopk.c): ORDER BY a vector distance or an fts5
rank of one table LIMIT k, joined with others. Distances: each query must
answer as the same one with the distance d written max(d, d), which nothing
recognises; ranks: as sqlite3. With a unique ORDER BY the rows must be
equal, else (ties) their distances or ranks. Random tables have duplicate
vectors and texts, NULL and zero vectors, rows without a partner or with
many; conditions on every table, LEFT JOINs, DESC, OFFSET, further terms,
subqueries, GROUP BY with min(distance), row_number() by the distance,
query vectors from subqueries, outer rows and one-row tables, scores made of them (1 - d, -rank); joins
and subqueries for all rows under a distance of another row. Exit 1 on a wrong answer.

--file: the tables are written to a file, and every query is the first of
its own process (tables that are not read as a whole).

usage: tools/probe_search_joins.py [--bin B] [--seed S] [--rounds N] [--queries N] [--file]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = "ant bee cat dog eel fox gnu hen ibis jay kit lynx".split()


FILE = False


def run(binary, start, qs):
    if FILE:
        with tempfile.TemporaryDirectory() as d:
            db = os.path.join(d, "x.db")
            one = lambda text: subprocess.run([binary, "--json", db], input=text, capture_output=True, text=True).stdout
            one(";\n".join(start) + ";\n")
            return [json.loads(one(("PRAGMA vector_recall = 1;\n" if "PRAGMA" in start[-1] else "") + q + ";\n").splitlines()[-1]) for q in qs]
    return run_all(binary, start + qs)[len(start):]


def run_all(binary, stmts):
    out = subprocess.run([binary, "--json"], input=";\n".join(stmts) + ";\n", capture_output=True, text=True).stdout.splitlines()
    return [json.loads(x) for x in out]


def joins(r, m, vec):
    """FROM lists with table m (the searched one; key column `doc`) and docs d, tags t."""
    left = r.choice(["JOIN", "LEFT JOIN"])
    return r.choice([(m + " %s docs d ON d.id = m.doc" % left, "md"), ("docs d JOIN " + m + " ON m.doc = d.id", "md"), (m + ", docs d WHERE d.id = m.doc", "md"),
                     (m + " JOIN docs d ON d.id = m.doc %s tags t ON t.doc = d.id" % left, "mdt"), (m + " %s tags t ON t.doc = m.doc" % left, "mt"),
                     ("docs d LEFT JOIN " + m + " ON m.doc = d.id", "md"), ("tags t JOIN docs d ON d.id = t.doc JOIN " + m + " ON m.doc = d.id", "mdt")])


SCORES = ["{}"] * 8 + ["1 - {}", "1 - {}", "100 * (1 - {} / 2)", "-{}", "round({}, 1)", "round(1 - {}, 2)"]


def query(r, m, key, rowid, more):
    key = r.choice(SCORES + (["1 / (1 + {})"] if "vec" in key else [])).format(key)
    frm, ts = joins(r, m, True)
    w = [x for x in more]
    for _ in range(r.choice([0, 0, 1, 1, 2])):
        t = r.choice(ts)
        w.append(r.choice({"m": ["m.%s %% 3 <> 1" % rowid, "m.doc < 40", "m.%s < 900" % rowid, "m.doc IN (3, 4, 5, 6, 7)"], "d": ["d.lang = 'en'", "d.id > 20", "d.title LIKE 't1%'", "d.lang IS NULL",
                           "d.lang = 'xx'"], "t": ["t.tag = 'a'", "t.tag IS NULL OR t.tag <> 'b'", "t.rowid % 2 = 0"]}[t]))
    if w:
        frm += (" AND " if " WHERE " in frm else " WHERE ") + " AND ".join("(%s)" % x for x in w)
    desc = r.choice(["", "", "", " DESC"])
    ids = ["m." + rowid] + (["d.id"] if "d" in ts else []) + (["t.rowid"] if "t" in ts else [])
    full = r.random() < 0.5
    order = key + desc + (", " + ", ".join(ids) if full else r.choice(["", "", ", m.doc"]))
    lim = " LIMIT %d" % r.choice([1, 3, 5, 10, 10, 25]) + r.choice(["", "", " OFFSET %d" % r.randint(1, 20)])
    cols = [key + " AS k"] + ids + (["d.title"] if "d" in ts else [])
    return "SELECT %s FROM %s ORDER BY %s%s" % (", ".join(cols), frm, order, lim), full, desc


def tables(r, n, nd):
    out = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, title TEXT, lang TEXT)", "CREATE TABLE tags (doc INT, tag TEXT)",
           "INSERT INTO docs VALUES " + ", ".join("(%d, 't%d', %s)" % (i, r.randint(1, 60), r.choice(["'en'", "'de'", "NULL"])) for i in range(1, nd + 1)),
           "INSERT INTO tags VALUES " + ", ".join("(%d, '%s')" % (r.randint(1, nd + 5), r.choice("abc")) for i in range(nd))]
    if r.random() < 0.5:
        out.append("CREATE INDEX tags_doc ON tags (doc)")
    return out


def vectors(r, binary, nq):
    d, n, nd = r.randint(2, 5), r.choice([700, 1500, 5000] if not FILE else [6000, 20000, 40000]), r.choice([30, 300, 2000] if not FILE else [300, 9000])
    vec = lambda: "[" + ",".join(str(r.choice([-1, 0, 1, 2, 0.5, -0.25]) if r.random() < 0.7 else round(r.gauss(0, 1), 2)) for _ in range(d)) + "]"
    odd = r.random() < 0.3
    row = lambda i: "(%d, %s, %s)" % (i, r.choice(["NULL"] + [str(r.randint(1, nd + 3))] * 20), "NULL" if odd and r.random() < 0.01 else "vector('%s')" % vec())
    start = tables(r, n, nd) + ["CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, e VECTOR(%d))" % d] + \
        ["INSERT INTO chunks VALUES " + ", ".join(row(i) for i in range(b, min(b + 500, n + 1))) for b in range(1, n + 1, 500)]
    if r.random() < 0.5:
        start.append("CREATE INDEX chunks_doc ON chunks (doc)")
    if r.random() < 0.4 and not odd:
        start += ["CREATE VECTOR INDEX vi ON chunks (e) METRIC %s" % r.choice(["cosine", "l2"]), "PRAGMA vector_recall = 1"]
    pairs = []
    for _ in range(nq):
        key = r.choice(["vec_distance_cosine(m.e, vector('%s'))", "vec_distance_l2(vector('%s'), m.e)"]) % vec()
        if r.random() < 0.15:
            by = r.choice(["m.doc", "d.id"])
            best, desc = r.choice([("min(%s)", ""), ("min(%s)", ""), ("max(1 - %s)", " DESC"), ("1 - min(%s)", " DESC"), ("min(round(%s, 1))", ""), ("round(max(1 / (1 + %s)), 2)", " DESC"), ("max(%s)", "")])
            q = "SELECT %s, %s AS k FROM %s%s GROUP BY %s ORDER BY k%s LIMIT %d" % (by, best % key, "chunks m JOIN docs d ON d.id = m.doc" if by == "d.id" or r.random() < 0.6 else "chunks m",
                                                                                     r.choice(["", " WHERE m.id % 5 > 0"]), by, desc, r.choice([1, 5, 10]))
            full = False
        elif r.random() < 0.3:  # the query vector from elsewhere in the statement (pinvec.c)
            metric, few = r.choice(["cosine", "l2"]), r.choice(["m.id <> a.id", "m.id > a.id", "m.doc = a.doc", "m.id % 3 = a.id % 3 AND m.id <> a.id"])
            to = "vec_distance_%s(m.e, %%s)" % metric
            one, lim, order = r.randint(1, 9), r.choice([1, 3, 10]), r.choice(["{} , m.id", "{} DESC, m.id", "1 - {} DESC, m.id"])
            q, key = r.choice([
                ("SELECT m.id FROM chunks m WHERE m.id <> %d ORDER BY %s LIMIT %d" % (one, order.format("K"), lim), to % ("(SELECT e FROM chunks WHERE id = %d)" % one)),
                ("SELECT m.id, a.id FROM chunks a, chunks m WHERE a.id = %d AND %s ORDER BY %s LIMIT %d" % (one, few, order.format("K"), lim), to % "a.e"),
                ("SELECT m.id, d.title FROM chunks m JOIN chunks a ON %s LEFT JOIN docs d ON d.id = m.doc WHERE a.id = %d ORDER BY %s LIMIT %d" % (few, one, order.format("K"), lim), to % "a.e"),
                ("WITH q AS (SELECT vector('%s') AS v) SELECT m.id FROM chunks m, q ORDER BY %s LIMIT %d" % (vec(), order.format("K"), lim), to % "q.v"),
                ("WITH q (v, w) AS (SELECT e, id FROM chunks WHERE id = %d) SELECT m.id FROM q LEFT JOIN chunks m ON m.id <> q.w ORDER BY %s LIMIT %d" % (one, order.format("K"), lim), to % "q.v"),
                ("SELECT a.id, (SELECT m.id FROM chunks m WHERE %s ORDER BY %s LIMIT 1) FROM chunks a WHERE a.id < 12" % (few, order.format("K")), to % "a.e"),
                ("SELECT a.id, (SELECT min(K) FROM chunks m WHERE %s) FROM chunks a WHERE a.id < 12" % few, to % "a.e"),
                ("SELECT a.id, (SELECT count(*) FROM chunks m WHERE %s AND K < 0.7) FROM chunks a WHERE a.id < 12" % few, to % "a.e"),
                ("SELECT m.id, min(K) FROM chunks m WHERE m.id %% 7 <> %d" % one, key),
                ("SELECT max(1 - K), m.doc FROM chunks m JOIN docs d ON d.id = m.doc WHERE d.lang = 'en'", key)])
            pairs.append((q.replace("K", key), q.replace("K", "max(%s, %s)" % (key, key)), "ORDER BY" in q or "SELECT a.id" in q))
            continue
        elif r.random() < 0.25:  # rows under a distance, one table or near ones of many (vecnear.c)
            c = r.choice([0.0, 0.001, 0.05, 0.3, 0.7, 1, 2.5])
            near = r.choice(["K < %s" % c, "K <= %s" % c, "%s > K" % c, "1 - K > %s" % (1 - c), "1 / (1 + K) >= %s" % (1 / (1 + c)), "K < %s AND m.id %% 5 <> 2" % c])
            few = r.choice(["a.id < 12", "a.id < 80", "a.id % 50 = 3", "a.doc = 4"])
            pair = r.choice(["", " AND m.id > a.id", " AND m.id <> a.id", " AND m.doc <> a.doc", " AND m.id < a.id + 1500", " AND m.doc = a.doc", " AND a.doc = m.doc AND m.id <> a.id", " AND m.doc = a.doc + 1"])
            same = r.choice([" AND m.doc = a.doc", " AND a.doc = m.doc AND m.id < a.id", " AND m.doc = a.doc AND m.id % 4 <> 1"])
            side, up = r.choice([("K", ""), ("K", ""), ("K", " NULLS LAST"), ("1 - K", " DESC"), ("1 / (1 + K)", " DESC"), ("round(K, 1)", ""), ("K", " DESC")])
            lim = "LIMIT %d" % r.choice([1, 3, 10, 40]) + r.choice(["", "", " OFFSET 5"])
            what = "count(*), sum(m.id), sum(a.id * m.id), min(K)"
            if "= a.doc" in same and nd >= 300 and r.random() < 0.3: few = "a.id > 0"
            q = r.choice([
                "SELECT %s FROM chunks a JOIN chunks m ON %s%s WHERE %s" % (what, near, pair, few),
                "SELECT %s FROM chunks a, chunks m WHERE %s AND %s%s" % (what, few, near, pair),
                "SELECT a.id, count(m.id), sum(m.id) FROM chunks a LEFT JOIN chunks m ON %s%s WHERE %s GROUP BY a.id ORDER BY a.id" % (near, pair, few),
                "SELECT a.id, m.id, d.title FROM docs d JOIN chunks a ON a.doc = d.id JOIN chunks m ON %s%s WHERE %s ORDER BY a.id, m.id LIMIT 200" % (near, pair, few),
                "SELECT a.id FROM chunks a WHERE %s AND EXISTS (SELECT 1 FROM chunks m WHERE m.id <> a.id AND %s) ORDER BY a.id" % (few, near),
                "SELECT a.id FROM chunks a WHERE %s AND %s EXISTS (SELECT 1 FROM chunks m WHERE m.id < a.id + 1200 AND %s) ORDER BY a.id" % (few, r.choice(["", "NOT"]), near),
                "SELECT a.id, m.id, %s FROM chunks a JOIN chunks m ON m.id > a.id WHERE %s ORDER BY %s%s, a.id, m.id %s" % (side, few, side, up, lim),
                "SELECT a.id, m.id FROM chunks a, chunks m WHERE %s AND m.id <> a.id AND %s ORDER BY %s%s, m.id, a.id %s" % (few, near, side, up, lim),
                "SELECT a.id, m.id, min(K) FROM chunks a JOIN chunks m ON m.id <> a.id WHERE %s GROUP BY a.id ORDER BY 1" % few,
                "SELECT a.id, m.id, min(K) FROM chunks a JOIN chunks m ON m.id <> a.id%s WHERE %s GROUP BY a.id ORDER BY 1" % (same, few),
                "SELECT x.aid, x.mid, x.d FROM (SELECT a.id AS aid, m.id AS mid, K AS d, %s() OVER (PARTITION BY a.id ORDER BY K%s) AS rn FROM chunks a JOIN chunks m ON m.id <> a.id%s WHERE %s) x WHERE x.rn <= %d ORDER BY 1, 3, 2" % (
                    r.choice(["row_number", "rank"]), r.choice([", m.id", ", m.id", " DESC, m.id"]), same, few, r.choice([1, 2, 5])),
                "SELECT count(*), sum(a.id) FROM chunks a WHERE EXISTS (SELECT 1 FROM chunks m WHERE m.id <> a.id%s AND %s)" % (same, near),
                "SELECT a.id, (SELECT count(*) FROM chunks m WHERE %s%s), (SELECT sum(m.id) FROM chunks m WHERE %s%s) FROM chunks a WHERE %s ORDER BY 1" % (near, same, near, same, few),
                "SELECT a.id, (SELECT m.id FROM chunks m WHERE m.id > 0%s ORDER BY K, m.id LIMIT 1) FROM chunks a WHERE %s ORDER BY 1" % (same, few),
                "SELECT a.id, a.doc, max(1 - K), count(*) OVER () FROM chunks a, chunks m WHERE %s AND m.id %% 5 <> 1 GROUP BY a.id, a.doc HAVING max(1 - K) > 0.3 ORDER BY 1" % few,
                "SELECT a.id, m.doc, min(K) FROM chunks a LEFT JOIN chunks m ON m.id > a.id WHERE %s GROUP BY a.id ORDER BY 1" % few,
                "SELECT a.doc, max(1 / (1 + K)) FROM chunks a JOIN chunks m ON m.doc = a.doc WHERE %s GROUP BY a.doc, a.id ORDER BY 1, 2" % few,
                "SELECT a.id, m.id, d.id FROM docs d JOIN chunks a ON a.doc = d.id %sJOIN chunks m ON m.id > a.id AND m.doc = d.id + 1 WHERE %s ORDER BY %s%s, a.id, m.id %s" % (r.choice(["", "LEFT "]), few, side, up, lim),
                "SELECT a.id, m.id FROM (SELECT * FROM chunks WHERE id %% 9 = 0) a JOIN chunks m ON m.doc IS NOT a.doc WHERE %s ORDER BY %s%s, a.id, m.id %s" % (few, side, up, lim),
                "SELECT count(*), sum(m.id) FROM chunks m WHERE " + near.replace("K", "vec_distance_cosine(m.e, vector('%s'))" % vec()),
                "SELECT a.id, m.id FROM (SELECT vector('%s') AS e, 1 AS id, 2 AS doc) a JOIN chunks m ON %s%s ORDER BY m.id" % (vec(), near, pair)])
            key = "K" if "K" in q else "vec_distance_cosine(m.e, " + q.split("vec_distance_cosine(m.e, ")[1].split("))")[0] + "))"
            real = "vec_distance_%s(%s)" % (r.choice(["cosine", "cosine", "l2"]), r.choice(["m.e, a.e", "a.e, m.e"])) if key == "K" else key
            pairs.append((q.replace(key, real), q.replace(key, "max(%s, %s)" % (real, real)), True))
            continue
        elif r.random() < 0.2:  # numbered by the distance (wintop.c)
            part, frm = r.choice(["", "", "PARTITION BY m.doc "]), r.choice(["chunks m", "chunks m", "chunks m JOIN docs d ON d.id = m.doc"])
            w = "row_number() OVER (%sORDER BY %s, m.id)" % (part, key)
            own = r.choice(["", "", " WHERE m.id % 5 > 0", " WHERE m.doc < 40"])
            q = "SELECT m.id, %s AS rn FROM %s%s LIMIT %d" % (w, frm, own, r.choice([1, 10, 20])) if r.random() < 0.4 else \
                "SELECT x.id, x.rn, d.title FROM (SELECT m.id, m.doc, %s AS rn FROM %s%s) x LEFT JOIN docs d ON d.id = x.doc WHERE x.rn <= %d ORDER BY x.rn, x.id" % (w, frm, own, r.choice([1, 3, 10]))
            full = True
        else:
            q, full, _ = query(r, "chunks m", key, "id", ["%s < %s" % (key, r.choice(["1", "0.5", "3"]))] if r.random() < 0.2 else [])
        pairs.append((q, q.replace(key, "max(%s, %s)" % (key, key)), full))
    res = run(binary, start, [x for p in pairs for x in p[:2]])
    return [(p[0], p[2], res[2 * i], res[2 * i + 1]) for i, p in enumerate(pairs)]


def ranks(r, binary, nq):
    n, nd = r.choice([700, 1500, 4000] if not FILE else [6000, 12000]), r.choice([30, 300, 2000])
    text = lambda: " ".join(WORDS[min(11, int(r.expovariate(0.5)))] for _ in range(r.randint(1, 12)))
    ext = r.random() < 0.5  # the fts5 table's rowid is the document's id, else a table between them
    start = tables(r, n, nd if not ext else n) + ["CREATE VIRTUAL TABLE f USING fts5(body)"] + \
        ["INSERT INTO f (rowid, body) VALUES " + ", ".join("(%d, '%s')" % (i, text()) for i in range(b, min(b + 500, n + 1))) for b in range(1, n + 1, 500)]
    qs = []
    for _ in range(nq):
        match = "f MATCH '%s'" % r.choice(["%s", "%s OR %s", "%s AND %s", "%s NOT %s", '"%s %s"']).replace("%s", "{}").format(*r.sample(WORDS, 2))
        q, full, _ = query(r, "f m", r.choice(["bm25(f)", "rank"]), "rowid", [match])
        q = q.replace("f m ", "f ").replace("f m,", "f,").replace("m.doc", "f.rowid").replace("m.rowid", "f.rowid").replace("rank", "f.rank")
        qs.append((q, full))
    res = run(binary, start, [q for q, _ in qs])
    db = sqlite3.connect(":memory:", isolation_level=None)
    for s in start:
        db.execute(s)
    out = []
    for (q, full), got in zip(qs, res):
        try:
            out.append((q, full, got, {"rows": [list(x) for x in db.execute(q)]}))
        except sqlite3.Error as e:
            out.append((q, full, got, {"error": str(e)}))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    ap.add_argument("--queries", type=int, default=30)
    ap.add_argument("--file", action="store_true")
    a = ap.parse_args()
    global FILE
    FILE = a.file
    total = wrong = 0
    close = lambda x, y: x == y or (isinstance(x, float) and isinstance(y, float) and abs(x - y) <= 1e-9 * max(abs(x), abs(y), 1e-9))
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        for q, full, got, want in (vectors if seed % 2 else ranks)(r, a.bin, a.queries):
            total += 1
            g, w = got.get("rows"), want.get("rows")
            if g is None or w is None: # (sqlite3 refuses MATCH on the right side of a LEFT JOIN)
                bad = (g is None) != (w is None) and "unable to use function MATCH" not in str(want)
            else:
                part = (lambda x: x) if full else (lambda x: [v for v in x if isinstance(v, float)][:1])
                bad = len(g) != len(w) or not all(all(map(close, part(x), part(y))) for x, y in zip(g, w))
            if bad:
                wrong += 1
                if wrong < 6:
                    print("WRONG seed %d: %s\n  want %s\n  got  %s" % (seed, q, str(want)[:300], str(got)[:300]))
    print("%d queries, %d wrong" % (total, wrong))
    sys.exit(1 if wrong or total < a.rounds * a.queries else 0)


if __name__ == "__main__":
    main()
