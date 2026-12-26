#!/usr/bin/env python3
"""The same search by meaning written in different ways: each has to give the
same rows, and none may take much longer than the plain one (the index, the
clusters or the int8 copies were not used then).

The plain form is ORDER BY vec_distance_cosine(c.emb, '[…]') LIMIT 10. The
others take the query vector from a subquery, a WITH table, a joined row, an
enclosing query, or put the search into a subquery, a join, a window
function. Per form the best of --times runs counts; a form fails if it takes
more than --most times the plain one's time per search, and 0.5 ms more.

    python3 tools/probe_vec_forms.py [--bin ./minidb] [--seed 1] [--rows 20000] [--dims 32] [--times 5] [--most 12] [--show]
"""
import argparse
import json
import os
import random
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# (searches, what it gives, SQL): Q is the query vector of row 5 of queries as a text. What it
# gives: "ids" the ten nearest; "near" how many are nearer than 0.1; "least" the least distance; "docs" the five nearest documents; "one" the nearest for each of 20 queries; "three" the three nearest for each.
FORMS = [
    (1, "ids", "SELECT c.id FROM chunks c ORDER BY vec_distance_cosine(c.emb, 'Q') LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c ORDER BY vec_distance_cosine('Q', c.emb) LIMIT 10"),
    (1, "ids", "SELECT id FROM (SELECT c.id AS id, vec_distance_cosine(c.emb, 'Q') AS d FROM chunks c) ORDER BY d LIMIT 10"),
    (1, "ids", "WITH s AS (SELECT c.id AS id, vec_distance_cosine(c.emb, 'Q') AS d FROM chunks c) SELECT id FROM s ORDER BY d LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c ORDER BY 1 - vec_distance_cosine(c.emb, 'Q') DESC LIMIT 10"),
    (1, "ids", "SELECT c.id, 1.0 - vec_distance_cosine(c.emb, 'Q') AS score FROM chunks c ORDER BY score DESC LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c ORDER BY vec_distance_cosine(c.emb, (SELECT emb FROM queries WHERE id = 5)) LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c, queries q WHERE q.id = 5 ORDER BY vec_distance_cosine(c.emb, q.emb) LIMIT 10"),
    (1, "ids", "SELECT c.id FROM queries q, chunks c WHERE q.id = 5 ORDER BY vec_distance_cosine(q.emb, c.emb) LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c JOIN queries q ON q.id = 5 ORDER BY vec_distance_cosine(c.emb, q.emb) LIMIT 10"),
    (1, "ids", "SELECT c.id FROM queries q CROSS JOIN chunks c WHERE q.id = 5 ORDER BY vec_distance_cosine(c.emb, q.emb) LIMIT 10"),
    (1, "ids", "WITH q AS (SELECT emb AS v FROM queries WHERE id = 5) SELECT c.id FROM chunks c, q ORDER BY vec_distance_cosine(c.emb, q.v) LIMIT 10"),
    (1, "ids", "WITH q(v) AS (SELECT vector('Q')) SELECT c.id FROM chunks c, q ORDER BY vec_distance_cosine(c.emb, q.v) LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c JOIN (SELECT emb FROM queries WHERE id = 5) q ORDER BY vec_distance_cosine(c.emb, q.emb) LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c JOIN docs d ON d.id = c.doc ORDER BY vec_distance_cosine(c.emb, 'Q') LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c JOIN docs d ON d.id = c.doc JOIN queries q ON q.id = 5 ORDER BY vec_distance_cosine(c.emb, q.emb) LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c LEFT JOIN docs d ON d.id = c.doc ORDER BY vec_distance_cosine(c.emb, 'Q') LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c, queries q WHERE q.id = 5 AND q.name = (SELECT name FROM queries WHERE id = 5) ORDER BY vec_distance_cosine(c.emb, q.emb) LIMIT 10"),
    (1, "ids", "SELECT id FROM chunks WHERE id IN (SELECT c.id FROM chunks c ORDER BY vec_distance_cosine(c.emb, 'Q') LIMIT 10) ORDER BY vec_distance_cosine(emb, 'Q')"),
    (1, "ids", "SELECT id FROM (SELECT c.id AS id, row_number() OVER (ORDER BY vec_distance_cosine(c.emb, 'Q')) AS rn FROM chunks c) WHERE rn <= 10 ORDER BY rn"),
    (1, "ids", "SELECT c.id FROM chunks c JOIN (SELECT id, vec_distance_cosine(emb, 'Q') AS d FROM chunks ORDER BY d LIMIT 10) h ON h.id = c.id ORDER BY h.d"),
    (1, "ids", "SELECT c.id FROM chunks c WHERE vec_distance_cosine(c.emb, 'Q') < 3 ORDER BY vec_distance_cosine(c.emb, 'Q') LIMIT 10"),
    (1, "ids", "SELECT c.id FROM chunks c WHERE c.emb IS NOT NULL ORDER BY vec_distance_cosine(c.emb, 'Q') LIMIT 10"),
    (1, "ids", "SELECT c.id, (SELECT title FROM docs d WHERE d.id = c.doc) FROM chunks c ORDER BY vec_distance_cosine(c.emb, 'Q') LIMIT 10"),
    (1, "near", "SELECT count(*) FROM chunks c WHERE vec_distance_cosine(c.emb, 'Q') < 0.1"),
    (1, "near", "SELECT count(*) FROM chunks c, queries q WHERE q.id = 5 AND vec_distance_cosine(c.emb, q.emb) < 0.1"),
    (1, "near", "SELECT count(*) FROM queries q JOIN chunks c ON vec_distance_cosine(q.emb, c.emb) < 0.1 WHERE q.id = 5"),
    (1, "near", "SELECT count(*) FROM chunks c WHERE vec_distance_cosine(c.emb, (SELECT emb FROM queries WHERE id = 5)) < 0.1"),
    (1, "near", "SELECT count(*) FROM chunks c WHERE 1 - vec_distance_cosine(c.emb, 'Q') > 0.9"),
    (1, "near", "SELECT count(*) FROM (SELECT vec_distance_cosine(c.emb, 'Q') AS d FROM chunks c) WHERE d < 0.1"),
    (1, "near", "WITH q AS (SELECT emb FROM queries WHERE id = 5) SELECT count(*) FROM chunks c, q WHERE vec_distance_cosine(c.emb, q.emb) < 0.1"),
    (1, "near", "SELECT (SELECT count(*) FROM chunks c WHERE vec_distance_cosine(c.emb, q.emb) < 0.1) FROM queries q WHERE q.id = 5"),
    (1, "least", "SELECT min(vec_distance_cosine(c.emb, 'Q')) FROM chunks c"),
    (1, "least", "SELECT min(d) FROM (SELECT vec_distance_cosine(c.emb, 'Q') AS d FROM chunks c)"),
    (1, "least", "SELECT vec_distance_cosine(c.emb, 'Q') AS d FROM chunks c ORDER BY d LIMIT 1"),
    (1, "least", "SELECT min(vec_distance_cosine(c.emb, q.emb)) FROM chunks c, queries q WHERE q.id = 5"),
    (1, "least", "SELECT min(vec_distance_cosine(c.emb, q.emb)) FROM queries q CROSS JOIN chunks c WHERE q.id = 5"),
    (1, "least", "SELECT (SELECT min(vec_distance_cosine(c.emb, q.emb)) FROM chunks c) FROM queries q WHERE q.id = 5"),
    (1, "docs", "SELECT c.doc, min(vec_distance_cosine(c.emb, 'Q')) AS d FROM chunks c GROUP BY c.doc ORDER BY d LIMIT 5"),
    (1, "docs", "SELECT c.doc, min(vec_distance_cosine(c.emb, q.emb)) AS d FROM chunks c, queries q WHERE q.id = 5 GROUP BY c.doc ORDER BY d LIMIT 5"),
    (1, "docs", "SELECT d.id, min(vec_distance_cosine(c.emb, 'Q')) AS x FROM docs d JOIN chunks c ON c.doc = d.id GROUP BY d.id ORDER BY x LIMIT 5"),
    (1, "docs", "SELECT doc, max(s) AS s FROM (SELECT c.doc AS doc, 1 - vec_distance_cosine(c.emb, 'Q') AS s FROM chunks c) GROUP BY doc ORDER BY s DESC LIMIT 5"),
    (1, "docs", "SELECT doc, d FROM (SELECT c.doc AS doc, vec_distance_cosine(c.emb, 'Q') AS d, row_number() OVER (PARTITION BY c.doc ORDER BY vec_distance_cosine(c.emb, 'Q')) AS rn FROM chunks c) WHERE rn = 1 ORDER BY d LIMIT 5"),
    (20, "one", "SELECT q.id, (SELECT c.id FROM chunks c ORDER BY vec_distance_cosine(c.emb, q.emb) LIMIT 1) FROM queries q WHERE q.id <= 20"),
    (20, "one", "SELECT q.id, (SELECT c.id FROM chunks c ORDER BY vec_distance_cosine(q.emb, c.emb) ASC LIMIT 1) AS best FROM queries q WHERE q.id <= 20 ORDER BY q.id"),
    (20, "one", "SELECT q.id, (SELECT id FROM (SELECT c.id AS id, vec_distance_cosine(c.emb, q.emb) AS d FROM chunks c) ORDER BY d LIMIT 1) FROM queries q WHERE q.id <= 20"),
    (20, "one", "SELECT q.id, c.id FROM queries q JOIN chunks c ON c.id = (SELECT b.id FROM chunks b ORDER BY vec_distance_cosine(b.emb, q.emb) LIMIT 1) WHERE q.id <= 20 ORDER BY 1"),
    (20, "one", "SELECT q, id FROM (SELECT q.id AS q, c.id AS id, row_number() OVER (PARTITION BY q.id ORDER BY vec_distance_cosine(c.emb, q.emb)) AS rn FROM queries q, chunks c WHERE q.id <= 20) WHERE rn = 1 ORDER BY 1"),
    (20, "three", "SELECT q.id, c.id FROM queries q JOIN chunks c ON c.id IN (SELECT b.id FROM chunks b ORDER BY vec_distance_cosine(b.emb, q.emb) LIMIT 3) WHERE q.id <= 20 ORDER BY 1, 2"),
    (20, "three", "SELECT q.id, c.id FROM queries q, chunks c WHERE q.id <= 20 AND c.id IN (SELECT b.id FROM chunks b ORDER BY vec_distance_cosine(b.emb, q.emb) LIMIT 3) ORDER BY 1, 2"),
    (20, "three", "SELECT q, id FROM (SELECT q.id AS q, c.id AS id, rank() OVER (PARTITION BY q.id ORDER BY vec_distance_cosine(c.emb, q.emb)) AS rn FROM queries q, chunks c WHERE q.id <= 20) WHERE rn <= 3 ORDER BY 1, 2"),
]


def vec(r, near):
    return "[" + ",".join("%.3f" % (x + r.gauss(0, 0.4)) for x in near) + "]"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rows", type=int, default=20000)
    ap.add_argument("--dims", type=int, default=32)
    ap.add_argument("--times", type=int, default=5)
    ap.add_argument("--most", type=float, default=12)
    ap.add_argument("--index", action="store_true", help="with a vector index")
    ap.add_argument("--show", action="store_true")
    a = ap.parse_args()
    r = random.Random(a.seed)
    mids = [[r.gauss(0, 1) for _ in range(a.dims)] for _ in range(50)]
    qs = [vec(r, mids[i % 50]) for i in range(200)]
    setup = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, title TEXT)", "CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, emb VECTOR(%d))" % a.dims,
             "CREATE TABLE queries (id INTEGER PRIMARY KEY, name TEXT, emb VECTOR(%d))" % a.dims]
    setup += ["INSERT INTO docs VALUES " + ",".join("(%d,'doc %d')" % (i, i) for i in range(1, a.rows // 5 + 2))]
    for i in range(0, a.rows, 500):
        setup.append("INSERT INTO chunks VALUES " + ",".join("(%d,%d,'%s')" % (k + 1, k // 5 + 1, vec(r, mids[k * 7 % 50])) for k in range(i, min(i + 500, a.rows))))
    setup.append("INSERT INTO queries VALUES " + ",".join("(%d,'q%d','%s')" % (i + 1, i + 1, q) for i, q in enumerate(qs)))
    if a.index:
        setup.append("CREATE VECTOR INDEX vi ON chunks (emb) METRIC cosine")
    p = subprocess.Popen([a.bin, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)

    def ask(sql):
        start = time.perf_counter()
        p.stdin.write(sql + ";\n")
        p.stdin.flush()
        line = p.stdout.readline()
        return time.perf_counter() - start, json.loads(line)

    for sql in setup:
        _, got = ask(sql)
        if not got["ok"]:
            sys.exit("%s: %s" % (sql[:60], got))
    want, plain, bad = {}, None, 0
    for n, kind, form in FORMS:
        sql = form.replace("Q", qs[4]) if "'Q'" in form else form
        best = 1e9
        for _ in range(a.times):
            took, got = ask(sql)
            best = min(best, took)
        rows = got.get("rows")
        gave = rows and [x[0] if kind in ("ids", "docs") else x[:2] for x in rows]
        want.setdefault(kind, gave)
        ms = best * 1000 / n
        plain = plain or ms
        why = "ERROR" if rows is None else "WRONG" if gave != want[kind] else "SLOW" if ms > plain * a.most and ms > plain + 0.5 else ""
        bad += bool(why)
        if why or a.show:
            print("%-5s %7.3f ms a search (plain %.3f)  %s%s" % (why or "ok", ms, plain, form, "" if rows is not None else "\n  %s" % got))
    p.stdin.close()
    print("%d forms, %d problems" % (len(FORMS), bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
