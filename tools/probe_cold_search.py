#!/usr/bin/env python3
"""Searches in a fresh process on a file, whose tables are read only as far as
an answer needs them (vec_cold.c, fts_cold.c, cold_join.c, coldsets.c): nearest
rows, best hits and scores of both, joined with documents, tags and a keyword
search, with conditions on any of them, against the same statements in one
session that has read everything (all searches exact).
usage: tools/probe_cold_search.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import subprocess
import tempfile

from probe_keyword_star import WORDS, match, same

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def setup(r, n):
    docs = max(3, n // r.choice([4, 8, 40]))
    word = lambda: WORDS[min(9, int(r.expovariate(0.35)))]
    middles = [[r.gauss(0, 1) for _ in range(8)] for _ in range(r.choice([3, 40]))]
    none = 0.01 if r.random() < 0.25 else 0

    def vec():
        if r.random() < none: return "NULL"
        m = r.choice(middles)
        return "'[%s]'" % ",".join("%.3f" % (x + r.gauss(0, 0.3)) for x in m)
    sql = ["CREATE TABLE d (id INTEGER PRIMARY KEY, name TEXT, ten INT)", "CREATE TABLE tags (doc INT, tag TEXT, PRIMARY KEY (doc, tag))%s" % r.choice(["", " WITHOUT ROWID"]),
           "CREATE TABLE c (id INTEGER PRIMARY KEY, doc INT, pos INT, body TEXT, head TEXT, v VECTOR(8))",
           "INSERT INTO d VALUES " + ",".join("(%d,'n%d',%d)" % (i, i % 7, i % r.choice([5, 5, 40])) for i in range(1, docs + 1)),
           "INSERT INTO tags VALUES " + ",".join("(%d,'t%d')" % (i, j) for i in range(1, docs + 1) for j in sorted({i % 3, i % 11 + 3}))]
    for k in range(0, n, 500):
        sql.append("INSERT INTO c VALUES " + ",".join("(%d,%d,%d,'%s','%s',%s)" % (
            i + 1, r.randint(1, docs), r.randint(0, 9), " ".join(word() for _ in range(r.randint(1, 9))), " ".join(word() for _ in range(r.randint(0, 3))), vec()) for i in range(k, min(n, k + 500))))
    sql += ["CREATE VIRTUAL TABLE f USING fts5(body, head, content='c', content_rowid='id')", "INSERT INTO f(f) VALUES ('rebuild')"]
    if r.random() < 0.5: sql.append("CREATE INDEX c_doc ON c(doc)")
    if r.random() < 0.3: sql.append("CREATE INDEX d_ten ON d(ten)")
    if r.random() < 0.85: sql.append("CREATE VECTOR INDEX c_v ON c(v) METRIC cosine")
    if r.random() < 0.4: sql += ["UPDATE c SET v = %s, pos = 3 WHERE id = %d" % (vec(), r.randint(1, n)), "DELETE FROM c WHERE id = %d" % (n // 2), "INSERT INTO f(f) VALUES ('rebuild')"]
    return sql


def nested(r, q, frm):
    """q reads its tables through a subquery or a WITH table"""
    inner = "SELECT c.id, c.doc, c.pos, c.body, c.head, c.v%s FROM %s" % (", d.name AS name, d.ten AS ten, d.id AS did" if " d ON" in frm else ", t.tag AS tag" if " tags t" in frm else "", frm)
    a, b = q.split(" FROM " + frm, 1)
    a, b = [x.replace("d.name", "c.name").replace("d.ten", "c.ten").replace("d.id", "c.did").replace("t.tag", "c.tag") for x in (a, b)]
    if r.random() < 0.5: return "%s FROM (%s) c%s" % (a, inner, b)
    return "WITH w AS (%s) %s FROM w AS c%s" % (inner, a, b)


def query(r):
    dist = "vec_distance_cosine(c.v, '[%s]')" % ",".join("%.2f" % r.gauss(0, 1) for _ in range(8))
    rank, k = r.choice(["bm25(f)", "f.rank", "bm25(f, 2.0, 0.5)"]), r.random()
    words = k < 0.6  # the keyword search takes part
    frm, w = "c", []
    if words:
        frm = r.choice(["f JOIN c ON c.id = f.rowid", "c JOIN f ON f.rowid = c.id"])
        w.append("f MATCH '%s'" % match(r))
    if r.random() < 0.6:
        frm += r.choice([" JOIN d ON d.id = c.doc", " JOIN d ON d.id = c.doc", " LEFT JOIN d ON d.id = c.doc", " JOIN tags t ON t.doc = c.doc"])
        if " d ON" in frm: w += r.choice([[], ["d.ten = 2"], ["d.ten = 2"], ["d.name <> 'n1'"], ["d.name = 'n3'", "d.ten < 3"], ["d.id < 9"]])
        else: w += r.choice([["t.tag = 't4'"], ["t.tag IN ('t1', 't7')"], []])
    w += r.choice([[], [], ["c.pos < 4"], ["c.pos = 2"], ["c.doc IN (SELECT id FROM d WHERE ten = 1)"], ["c.id > 100"], ["c.v IS NOT NULL"]])
    where = " WHERE " + " AND ".join(w) if w else ""
    by = r.choice([rank, rank, dist, dist, "%s + 0.1 * %s" % (dist, rank), "round(%s, 1)" % dist]) if words else r.choice([dist, dist, dist, "1 - %s" % dist])
    desc = " DESC" if by.startswith("1 - ") else ""
    name = r.choice(["", ", c.body", ", c.doc"] + ([", d.name", ", d.name"] if " d ON" in frm else []) + ([", snippet(f, 0, '[', ']', '..', 4)", ", f.head"] if words else []))
    lim = r.choice([1, 3, 10])
    k = r.random()
    seen = (lambda q: nested(r, q, frm)) if not words and r.random() < 0.5 else (lambda q: q)
    if k < 0.7: return seen("SELECT c.id%s FROM %s%s ORDER BY %s%s, c.id LIMIT %d" % (name, frm, where, by, desc, lim))
    if k < 0.85: return seen("SELECT c.doc, min(%s) AS m FROM %s%s GROUP BY c.doc ORDER BY m, c.doc LIMIT %d" % (dist, frm, where, lim))
    if k < 0.92: return "SELECT count(*), sum(c.pos) FROM %s%s" % (frm, where)
    return seen("SELECT c.id, %s AS s FROM %s%s ORDER BY s%s, c.id LIMIT %d" % (by, frm, where, desc, lim))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    env = dict(os.environ, MINIDB_VECTOR_RECALL="1")
    total = wrong = failed = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        load = setup(r, a.rows or r.choice([5000, 9000, 16000]))
        asked = [query(r) for _ in range(a.queries)]
        with tempfile.TemporaryDirectory() as tmp:
            db = os.path.join(tmp, "t.db")
            run = lambda text: [json.loads(x) for x in subprocess.run([a.bin, "--json", db], input=text, text=True, capture_output=True, env=env).stdout.splitlines()]
            made = run(";\n".join(load) + ";\n")
            if len(made) != len(load) or not all(x["ok"] for x in made):
                print("round %d: %s" % (i, next((x for x in made if not x["ok"]), "ended early")))
                wrong += 1
                continue
            want = run("SELECT count(*), sum(length(body)), count(v) FROM c; SELECT count(*), sum(ten) FROM d; SELECT count(*), max(tag) FROM tags; SELECT count(*), sum(length(body)) FROM f;\n" * 3 + ";\n".join(asked) + ";\n")[12:]
            for q, w in zip(asked, want):
                got = run(q + ";\n")
                g = got[0] if len(got) == 1 else {}
                total += 1
                failed += not w["ok"]
                if g.get("ok") != w["ok"] or not same(g.get("rows"), w.get("rows")):
                    wrong += 1
                    if wrong <= 5: print("round %d: %s\n  cold %s\n  warm %s" % (i, q, str(g.get("rows", g))[:300], str(w.get("rows", w))[:300]))
    print("%d queries, %d fail, %d wrong" % (total, failed, wrong))
    return 1 if wrong else 0


if __name__ == "__main__":
    raise SystemExit(main())
