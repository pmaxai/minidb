#!/usr/bin/env python3
"""Searches whose rows are filtered by conditions on other tables, as
applications write them: documents, their chunks with a keyword index and
vectors, tags, JSON metadata; the filter in a join, in IN (SELECT …), in
EXISTS; JSON fields, lists in JSON (json_each: jsonhas.c), dates, LIKE,
counts of tags, narrow ones and wide ones. Keyword searches, counts and
groups are compared with sqlite3; searches by a vector with the same rows
stored first and sorted then.

    python3 tools/probe_search_filters.py [--bin ./minidb] [--seed 1] [--rounds 4] [--queries 60] [--docs 3000]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = "train fuel engine road city river bridge paper garden music winter summer green metal glass stone cloud light sound water".split()


def vector(r):
    return "[" + ",".join("%.2f" % r.gauss(0, 1) for _ in range(8)) + "]"


def meta(r):
    d = {"team": r.choice(["core", "sales", "ops", "legal", None, 7]), "stars": r.choice([1, 2, 3, 4, 5, 2.5, "3"]), "labels": r.sample(["a", "b", "c", "A", 1, 2.0, None, True, "x\"y", [1], "\u00e9"], r.randint(0, 4)), "by": {"id": r.randint(1, 50)}}
    if r.random() < 0.1:
        d["labels"] = r.choice(["a", 5, None, {"k": "a", "l": 2}])
    for k in list(d):
        if r.random() < 0.05:
            del d[k]
    return json.dumps(d, ensure_ascii=r.random() < 0.5)


def quoted(x):
    return "NULL" if x is None else str(x) if not isinstance(x, str) else "'" + x.replace("'", "''") + "'"


def setup(r, nd):
    s = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, title TEXT, owner INT, day TEXT, meta TEXT, lang TEXT)", "CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, pos INT, body TEXT, emb %s)" % "VECTOR(8)", "CREATE TABLE tags (doc INT, tag TEXT)"]
    s += [x for x in ["CREATE INDEX chunks_doc ON chunks(doc)", "CREATE INDEX tags_doc ON tags(doc)", "CREATE INDEX docs_owner ON docs(owner)", "CREATE INDEX tags_tag ON tags(tag, doc)"] if r.random() < 0.6]
    many = lambda t, rows: ["INSERT INTO %s VALUES %s" % (t, ", ".join(rows[i:i + 500])) for i in range(0, len(rows), 500)]
    s += many("docs", ["(%d, %s, %d, '%d-%02d-%02d', %s, %s)" % (i, quoted(" ".join(r.sample(WORDS, 2)) + " %d" % i), r.randint(1, nd // 20), r.randint(2020, 2025), r.randint(1, 12), r.randint(1, 28), quoted(None if r.random() < 0.02 else meta(r)), quoted(r.choice(["de", "en", "en", "fr", None]))) for i in range(1, nd + 1)])
    s += many("chunks", ["(%d, %s, %d, %s, '%s')" % (i, quoted(r.randint(1, nd) if r.random() < 0.97 else None), i % 4, quoted(" ".join(r.choices(WORDS, [1 / (k + 1) for k in range(len(WORDS))], k=r.randint(3, 20)))), vector(r)) for i in range(1, nd * 3)])
    s += many("tags", ["(%d, '%s')" % (r.randint(1, nd), r.choice(["red", "blue", "new", "old", "rare" if r.random() < 0.1 else "hot"])) for _ in range(nd * 2)])
    return s + ["CREATE VIRTUAL TABLE f USING fts5(body, content='chunks', content_rowid='id')", "INSERT INTO f(f) VALUES ('rebuild')"]


def element(r):
    return r.choice(["'a'", "'b'", "1", "2", "'A'", "'x\"y'", "'\u00e9'", "'[1]'", "5", "NULL", "'zz'"])


def condition(r, nd):
    each = "json_each(d.meta, '$.%s')" % r.choice(["labels", "labels", "labels", "team", "by", "none"])
    return r.choice([
        "d.lang = 'de'", "d.lang <> 'en'", "d.lang IS NULL", "d.owner = %d" % r.randint(1, nd // 20), "d.owner IN (%d, %d)" % (r.randint(1, nd // 20), r.randint(1, nd // 20)), "c.doc = %d" % r.randint(1, nd), "c.doc < %d" % r.choice([20, nd // 2]), "c.pos = 0",
        "json_extract(d.meta, '$.team') = %s" % r.choice(["'ops'", "7", "'none'"]), "d.meta ->> 'stars' >= %s" % r.choice(["4", "'3'"]), "json_extract(d.meta, '$.by.id') = %d" % r.randint(1, 50), "d.day >= '%d-%02d'" % (r.randint(2020, 2025), r.randint(1, 12)), "strftime('%%Y', d.day) = '%d'" % r.randint(2020, 2025),
        "d.title LIKE '%%%s%%'" % r.choice(WORDS), "lower(d.title) LIKE '%s%%'" % r.choice(WORDS), "d.meta LIKE '%legal%'",
        "EXISTS (SELECT 1 FROM tags t WHERE t.doc = d.id AND t.tag = '%s')" % r.choice(["red", "rare"]), "NOT EXISTS (SELECT 1 FROM tags t WHERE t.doc = d.id)", "d.id IN (SELECT doc FROM tags WHERE tag = '%s')" % r.choice(["red", "rare"]), "(SELECT count(*) FROM tags t WHERE t.doc = d.id) > %d" % r.randint(0, 4),
        "%sEXISTS (SELECT 1 FROM %s WHERE value = %s)" % (r.choice(["", "", "NOT "]), each, element(r)), "EXISTS (SELECT * FROM %s j WHERE j.value IN (%s, %s))" % (each, element(r), element(r)), "%s %sIN (SELECT value FROM %s)" % (element(r), r.choice(["", "", "NOT "]), each), "EXISTS (SELECT 1 FROM %s WHERE key = 0 AND value = 'a')" % each])


def where(r, nd):
    w = [condition(r, nd)]
    while r.random() < 0.3:
        w.append(condition(r, nd))
    if len(w) > 1 and r.random() < 0.3:
        return "(" + " OR ".join(w) + ")"
    return " AND ".join(w)


def query(r, nd):
    """(a query, the same for sqlite3 or one that stores the rows first)"""
    w = where(r, nd)
    m = r.choice(["river OR winter", "train", "fuel engine", "ga* NOT road", '"train fuel"', "stone"])
    join = "FROM chunks c JOIN docs d ON d.id = c.doc"
    k = r.random()
    if k < 0.25:
        q = "SELECT f.rowid FROM f JOIN chunks c ON c.id = f.rowid JOIN docs d ON d.id = c.doc WHERE f MATCH '%s' AND %s ORDER BY f.rank, f.rowid LIMIT %d" % (m, w, r.choice([5, 10, 30]))
        return q, None
    if k < 0.4:
        return "SELECT rowid FROM f WHERE f MATCH '%s' AND rowid IN (SELECT c.id %s WHERE %s) ORDER BY rank, rowid LIMIT %d" % (m, join, w, r.choice([5, 10, 30])), None
    if k < 0.5:
        return r.choice(["SELECT count(*), sum(c.id) %s WHERE %s", "SELECT d.lang, count(*), max(c.id) %s WHERE %s GROUP BY d.lang ORDER BY 1", "SELECT count(*) FROM chunks WHERE id IN (SELECT c.id %s WHERE %s)", "SELECT c.id %s WHERE %s ORDER BY d.day DESC, c.id LIMIT 12"]) % (join, w), None
    if k < 0.6:
        return "SELECT count(*), sum(f.rowid) FROM f JOIN chunks c ON c.id = f.rowid JOIN docs d ON d.id = c.doc WHERE f MATCH '%s' AND %s" % (m, w), None
    dist = "vec_distance_%s(c.emb, '%s')" % (r.choice(["cosine", "l2"]), vector(r))
    n = r.choice([3, 10, 25])
    form = "%s WHERE %s" % (join, w)
    if "c." not in w and k < 0.8:
        form = r.choice(["FROM chunks c WHERE c.doc IN (SELECT d.id FROM docs d WHERE %s)", "FROM chunks c WHERE EXISTS (SELECT 1 FROM docs d WHERE d.id = c.doc AND %s)"]) % w
    return "SELECT c.id %s ORDER BY %s LIMIT %d" % (form, dist, n), "WITH x AS MATERIALIZED (SELECT c.id, %s AS dist %s) SELECT id FROM x ORDER BY dist LIMIT %d" % (dist, form, n)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--docs", type=int, default=3000)
    a = ap.parse_args()
    total = wrong = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load = setup(r, a.docs)
        qs = [query(r, a.docs) for _ in range(a.queries)]
        script = load + [q for one, other in qs for q in ([one, one] + ([other] if other else []))]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(script) + ";\n", capture_output=True, text=True)
        lines = out.stdout.splitlines()
        if out.returncode or len(lines) != len(script):
            print("seed %d: exit %d, %d answers to %d statements\n%s" % (seed, out.returncode, len(lines), len(script), out.stderr[-2000:]))
            wrong += 1
            continue
        db = sqlite3.connect(":memory:")
        for s in load:
            db.execute(s)
        at = len(load)
        for one, other in qs:
            got = [json.loads(x) for x in lines[at:at + (3 if other else 2)]]
            at += len(got)
            total += 1
            want = got[2].get("rows") if other else [list(x) for x in db.execute(one)]
            for g in got[:2]:
                if g.get("rows") != want:
                    wrong += 1
                    print("seed %d: %s\n  minidb %s\n  wanted %s" % (seed, one[:700], str(g)[:300], str(want)[:300]))
                    break
    print("%d queries, %d wrong" % (total, wrong))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
