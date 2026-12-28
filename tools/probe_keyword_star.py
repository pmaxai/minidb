#!/usr/bin/env python3
"""Joins of a keyword search with the table of its texts, and with that one's
parents, which are one query on the large table with the hits as a condition and
bm25() as a value of its rows (src/ftshits.c, starjoin.c): scores put together
with distances, best rows, groups, sums, windows and DISTINCT, against the same
statements a row at a time (MINIDB_FILTER_SCAN=rows), and sqlite3 where no
vectors are read. Texts of few and many words, rowids with gaps, rows without a
vector, chunks that the search does not know and the other way round.
usage: tools/probe_keyword_star.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = ["ledger", "harbor", "signal", "copper", "meadow", "lantern", "orbit", "thread", "granite", "willow"]


def setup(r, n):
    gaps, docs = r.random() < 0.4, r.choice([20, 300, max(2, n // 6)])
    word = lambda: WORDS[min(9, int(r.expovariate(0.4)))]
    ids, at = [], 0
    for _ in range(n):
        at += r.choice([1, 1, 1, 5]) if gaps else 1
        ids.append(at)
    vec = lambda: "NULL" if r.random() < 0.02 else "'[%s]'" % ",".join("%.2f" % r.gauss(0, 1) for _ in range(4))
    rows = [(i, r.randint(1, docs), r.randint(0, 9), " ".join(word() for _ in range(r.randint(1, 9))), " ".join(word() for _ in range(r.randint(0, 3))), vec()) for i in ids]
    sql = ["CREATE TABLE d (id INTEGER PRIMARY KEY, name TEXT, ten INT)",
           "CREATE TABLE c (id INTEGER PRIMARY KEY, doc INT, pos INT, body TEXT, head TEXT, v VECTOR(4))"]
    sql.append("INSERT INTO d VALUES " + ",".join("(%d,'n%d',%d)" % (i, i % 7, i % 5) for i in range(1, docs + 1) if r.random() < 0.97))
    own = r.random() < 0.3
    sql.append("CREATE VIRTUAL TABLE f USING fts5(body, head%s)" % ("" if own else ", content='c', content_rowid='id'"))
    for k in range(0, n, 500):
        sql.append("INSERT INTO c VALUES " + ",".join("(%d,%d,%d,'%s','%s',%s)" % x for x in rows[k:k + 500]))
    drop = " WHERE id % 11 > 0" if r.random() < 0.3 else ""  # (chunks that the search does not know)
    sql.append("INSERT INTO f(rowid, body, head) SELECT id, body, head FROM c%s" % drop)
    if own and r.random() < 0.6: sql.append("INSERT INTO f(rowid, body, head) VALUES (%d, 'ledger copper', 'signal'), (%d, 'orbit', '')" % (at + 5, at + 9))
    if r.random() < 0.4: sql.append("CREATE INDEX c_doc ON c(doc)")
    if own or drop == "":
        if r.random() < 0.3: sql.append("DELETE FROM f WHERE rowid = %d" % r.choice(ids)) if own else None
    return [s for s in sql if s]


def match(r):
    w = lambda: r.choice(WORDS[:6]) if r.random() < 0.8 else r.choice(WORDS)
    k = r.randrange(9)
    return ["%s" % w(), "%s OR %s" % (w(), w()), "%s OR %s OR %s" % (w(), w(), w()), "%s %s" % (w(), w()), "%s NOT %s" % (w(), w()), '"%s %s"' % (w(), w()), "%s*" % w()[:3],
            "body : %s" % w(), "head : %s OR %s" % (w(), w())][k]


def query(r):
    rank = r.choice(["bm25(f)", "bm25(f)", "f.rank", "bm25(f, 2.0, 0.5)", "-bm25(f)", "abs(bm25(f))"])
    dist = "vec_distance_cosine(c.v, '[%s]')" % ",".join("%.2f" % r.gauss(0, 1) for _ in range(4))
    k = r.random()
    score = rank if k < 0.4 else "%s + %s * %s" % (dist, r.choice(["0.1", "1", "0.02"]), rank) if k < 0.8 else r.choice(["coalesce(%s, 1) + %s", "(1 - %s) * %s", "round(%s, 2) + round(%s, 2)"]) % (dist, rank)
    parent = r.random() < 0.45
    frm = r.choice(["f JOIN c ON c.id = f.rowid", "c JOIN f ON f.rowid = c.id", "f, c"])
    on = " AND c.id = f.rowid" if frm == "f, c" else ""
    if parent: frm += r.choice([" JOIN d ON d.id = c.doc", " JOIN d ON d.id = c.doc", " LEFT JOIN d ON d.id = c.doc"])
    more = r.choice(["", "", "", " AND c.pos < 4", " AND c.pos = 2", " AND c.id %% 3 = %d" % r.randrange(3), " AND c.doc > 5", " AND c.v IS NOT NULL", " AND c.body LIKE '%or%'", " AND f.rowid > 40"] + ([" AND d.ten = 2", " AND d.name <> 'n1'"] if parent else []))
    w = " WHERE f MATCH '%s'%s%s" % (match(r), on, more)
    lim, desc = r.choice([1, 5, 20]), r.choice(["", " DESC"])
    key = r.choice(["c.doc", "c.pos", "d.id", "d.name", "d.ten"] if parent else ["c.doc", "c.pos"])
    texts = ["f.body", "f.head || c.pos", "snippet(f, 0, '[', ']', '..', 4)", "highlight(f, 0, '<', '>')", "highlight(f, 1, '<', '>')", "substr(f.head, 1, 3)"]
    agg = r.choice(["sum(%s)", "max(%s)", "min(%s)", "avg(%s)", "count(%s)"]) % score
    return r.choice([
        "SELECT c.id, %s AS s FROM %s%s ORDER BY s%s, c.id LIMIT %d" % (score, frm, w, desc, lim),
        "SELECT c.id FROM %s%s ORDER BY %s%s, c.id LIMIT %d" % (frm, w, score, desc, lim),
        "SELECT f.rowid, c.pos%s FROM %s%s ORDER BY %s%s, f.rowid LIMIT %d" % (", d.name" if parent else "", frm, w, score, desc, lim),
        "SELECT %s, %s AS a, count(*) FROM %s%s GROUP BY %s ORDER BY 1 LIMIT 50" % (key, agg, frm, w, key),
        "SELECT %s, %s AS a FROM %s%s GROUP BY %s ORDER BY round(a, 9)%s, 1 LIMIT %d" % (key, agg, frm, w, key, desc, lim),
        "SELECT count(*), sum(c.pos), %s FROM %s%s" % (agg, frm, w),
        "SELECT c.id, %s FROM %s%s ORDER BY %s%s, c.id LIMIT %d" % (r.choice(texts), frm, w, score, desc, lim),
        "SELECT %s, count(*) FROM %s%s GROUP BY 1 ORDER BY 2 DESC, 1 LIMIT %d" % (r.choice(texts), frm, w, lim),
        "SELECT c.id FROM %s%s AND %s ORDER BY %s%s, c.id LIMIT %d" % (frm, w, r.choice(["f.head > 'm'", "f.head = c.head", "length(f.body) > 20", "%s < -1" % rank, "%s < '-0.5'" % rank]), score, desc, lim),
        "SELECT DISTINCT %s FROM %s%s ORDER BY 1 LIMIT 40" % (key, frm, w),
        "SELECT id, n FROM (SELECT c.id, row_number() OVER (PARTITION BY %s ORDER BY %s, c.id) AS n FROM %s%s) WHERE n <= 2 ORDER BY id LIMIT 60" % (key, score, frm, w),
        "SELECT %s, count(*) FROM %s%s GROUP BY %s ORDER BY 1" % (key, frm, w, key),
        "SELECT c.id FROM %s%s ORDER BY %s, c.id LIMIT %d" % (frm, w, dist, lim),
    ])


def near(a, b):
    if a == b: return True
    if isinstance(a, float) or isinstance(b, float): return isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) <= 1e-9 * max(1, abs(a), abs(b))
    return False


def same(x, y):
    if x is None or y is None: return x is y
    return len(x) == len(y) and all(len(p) == len(q) and all(near(u, v) for u, v in zip(p, q)) for p, q in zip(x, y))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=8)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    total = failed = wrong = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        load = setup(r, a.rows or r.choice([4200, 6000, 12000]))
        asked = [query(r) for _ in range(a.queries)]
        asked += r.sample(asked, len(asked) // 3)
        text = ";\n".join(load + asked) + ";\n"
        run = lambda env: [json.loads(x) for x in subprocess.run([a.bin, "--json"], input=text, text=True, capture_output=True, env=dict(os.environ, **env)).stdout.splitlines()]
        got, want = run({}), run({"MINIDB_FILTER_SCAN": "rows"})
        if len(got) != len(load) + len(asked) or not all(x["ok"] for x in got[:len(load)]):
            print("round %d: %d answers to %d statements" % (i, len(got), len(load) + len(asked)))
            print(next((x for x in got[:len(load)] if not x["ok"]), ""))
            wrong += 1
            continue
        db = sqlite3.connect(":memory:")
        for s in load: db.execute(s)
        for q, x, y in zip(asked, got[len(load):], want[len(load):]):
            total += 1
            w = y.get("rows")
            if "vec_" not in q:
                try: w = [list(row) for row in db.execute(q)]
                except sqlite3.Error: pass  # (bm25() in an aggregate)
            failed += w is None
            if not same(x.get("rows"), w):
                wrong += 1
                if wrong <= 5: print("round %d: %s\n  got  %s\n  want %s" % (i, q, str(x.get("rows", x))[:260], str(w)[:260]))
    print("%d queries, %d fail, %d wrong" % (total, failed, wrong))
    return 1 if wrong else 0


if __name__ == "__main__":
    raise SystemExit(main())
