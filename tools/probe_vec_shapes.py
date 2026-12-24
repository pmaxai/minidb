#!/usr/bin/env python3
"""Vector searches as applications write them, against sqlite3 with the
distance functions written in Python: the table under its name or an alias,
with conditions, joined with its documents before or after it, nearest per
row of another table (correlated, joined), in IN and FROM subqueries, WITH,
UNION, groups (the best chunk per document) and windows, by scores made of a
distance, combined with a keyword search (reciprocal ranks); missing vectors;
without a vector index, and with one at recall 1.

  tools/probe_vec_shapes.py [--bin B] [--seed S] [--rounds N] [--queries N] [--file]"""
import argparse
import json
import math
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

WORDS = ["alpha", "beta", "gamma", "delta", "moon", "sun"]


def cosine(a, b):
    if a is None or b is None:
        return None
    a, b = json.loads(a), json.loads(b)
    d = math.sqrt(sum(x * x for x in a)) * math.sqrt(sum(x * x for x in b))
    return None if d == 0 else 1 - sum(x * y for x, y in zip(a, b)) / d


def l2(a, b):
    if a is None or b is None:
        return None
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(json.loads(a), json.loads(b))))


def vec(r, dims):
    return "[" + ",".join(str(r.randint(-20, 20) / 4) for _ in range(dims - 1)) + ",1.5]"  # (never all 0)


def limit(r, always=False):
    return r.choice(["", ""] * (not always) + [" LIMIT 3", " LIMIT 5", " LIMIT 1", " LIMIT 10", " LIMIT 4 OFFSET 2"])


def shape(r, dims):
    q = "'%s'" % vec(r, dims)
    fn = r.choice(["vec_distance_cosine", "vec_distance_cosine", "vec_distance_l2"])
    al = r.choice([None, "x"])
    n = al or "c"
    item = "chunks" + (" " + al if al else r.choice([" c", " AS c"]))
    d = f"{fn}({n}.v, {q})" if r.random() < 0.8 else f"{fn}({q}, {n}.v)"
    some = r.choice(["", "", f" AND {n}.id > {r.randint(1, 200)}", f" AND {n}.lang = 'en'", f" AND {n}.doc IN (1, 2, 3, 4)", f" AND {d} < {r.choice([0.3, 0.8, 9.0])}", f" AND {n}.doc BETWEEN 2 AND 9", f" AND {n}.lang <> 'de'", f" AND {n}.lang IN ('de', 'fr')", f" AND ({n}.doc < 5 OR {n}.doc > 25)", f" AND {n}.doc NOT IN (2, 3, 9) AND {n}.lang = 'en'", f" AND {n}.id % 3 = 1", f" AND NOT ({n}.lang = 'en')", f" AND ({n}.lang = 'fr' OR {n}.id % 2 = 0)"])
    there = f"{n}.v IS NOT NULL"
    k = r.randint(0, 17)
    if k in (0, 1):
        sel = r.choice([f"{n}.id", f"{n}.id, round({d}, 4)", f"{n}.id, {n}.doc, round(1 - {d}, 4) AS score"])
        return f"SELECT {sel} FROM {item} WHERE {there}{some} ORDER BY {r.choice([d, d, d + ' ASC'])}, {n}.id{limit(r, True)}"
    if k == 2:
        return f"SELECT {n}.id, round(1 - {d}, 4) AS score FROM {item} WHERE {there}{some} ORDER BY 1 - {d} DESC, {n}.id{limit(r, True)}"
    if k in (3, 4):
        j = r.choice([f"{item} JOIN docs d ON d.id = {n}.doc", f"docs d JOIN {item} ON {n}.doc = d.id"])
        return f"SELECT d.title, {n}.id, round({d}, 4) FROM {j} WHERE {there}{some}{r.choice(['', ' AND d.cat = 1', ' AND d.cat < 3'])} ORDER BY {d}, {n}.id{limit(r, True)}"
    if k == 5:
        return f"SELECT id, title FROM docs WHERE id IN (SELECT {n}.doc FROM {item} WHERE {there}{some} ORDER BY {d}, {n}.id{limit(r, True)}) ORDER BY id"
    if k == 6:
        return f"WITH near AS (SELECT {n}.id AS id, {n}.doc AS doc, {d} AS dist FROM {item} WHERE {there}{some} ORDER BY dist, {n}.id LIMIT 12) SELECT d.id, round(min(near.dist), 4), count(*) FROM near JOIN docs d ON d.id = near.doc GROUP BY d.id ORDER BY min(near.dist), d.id{limit(r)}"
    if k == 7:
        return f"SELECT {n}.doc, round(min({d}), 4) AS best FROM {item} WHERE {there}{some} GROUP BY {n}.doc ORDER BY best, {n}.doc{limit(r)}"
    if k in (8, 9):
        what = r.choice([f"{n}.id", f"round({fn}({n}.v, qs.v), 4)", f"{n}.txt"])
        return f"SELECT qs.id, (SELECT {what} FROM {item} WHERE {there}{some} ORDER BY {fn}({n}.v, qs.v), {n}.id LIMIT 1) FROM qs ORDER BY 1"
    if k == 10:
        return f"SELECT qs.id, {n}.id, round({fn}({n}.v, qs.v), 4) FROM qs JOIN {item} ON {fn}({n}.v, qs.v) < {r.choice([0.2, 0.5, 6.0])} WHERE {there}{some} ORDER BY 1, {fn}({n}.v, qs.v), 2{limit(r)}"
    if k == 11 and r.random() < 0.5:
        digits = r.choice([0, 1, 2, 4])
        score = r.choice([f"round(1 - {d}, {digits})", f"round(100 * (1 - {d}))", f"1 - round({d}, {digits})", f"round({d}, {digits})", f"round(1.0 / (1 + {d}), {digits})"])
        op = r.choice(["<", "<="]) if score.startswith("round(vec") else r.choice([">", ">="])
        least = r.choice(["50", "20", "81"]) if "100" in score else r.choice(["0.5", "0.4", "0.25", "0.83", "0", "1"])
        return f"SELECT id, r FROM (SELECT {n}.id AS id, {score} AS r FROM {item} WHERE {there}{some}) WHERE r {op} {least} ORDER BY {r.choice(['r DESC, id', 'r, id', 'id'])}{limit(r)}"
    if k == 11:
        return f"SELECT id, r FROM (SELECT {n}.id AS id, round({d}, 4) AS r FROM {item} WHERE {there}{some}) WHERE r < {r.choice([0.4, 1.0, 8.0])} ORDER BY r, id{limit(r)}"
    if k == 12 and r.random() < 0.5:
        w = r.choice(["row_number()", "row_number()", "rank()"])
        by = r.choice([f"{fn}(b.v, a.v)", f"{fn}(a.v, b.v)", f"{fn}(b.v, a.v), b.id", f"{fn}(b.v, a.v), b.lang DESC, b.id"])
        if w == "row_number()" and not by.endswith("b.id"):
            by += ", b.id"
        out = r.choice(["", " ORDER BY x, rn, y"]) if by.endswith("b.id") else " ORDER BY x, rn, y"
        a = r.choice(["chunks a", "chunks a", "qs a"])
        on = r.choice(["", " AND a.id <> b.id", " AND b.id <> a.id", " AND b.id IS NOT a.id", " AND b.id > a.id"]) + some.replace(n + ".", "b.")
        j = r.choice([f"{a}, chunks b WHERE", f"chunks b, {a} WHERE", f"{a} JOIN chunks b ON"])
        return (f"SELECT x, y, rn FROM (SELECT a.id AS x, b.id AS y, {w} OVER (PARTITION BY {r.choice(['a.id', 'a.id', 'a.id, 1', 'b.lang, a.id'])} ORDER BY {by}) AS rn FROM {j} a.id < {r.choice([9, 40])} AND b.v IS NOT NULL AND a.v IS NOT NULL{on}) "
                f"WHERE rn <= {r.randint(1, 4)}{out}")
    if k == 12:
        return f"SELECT qs.id, id2, rn FROM (SELECT qs.id AS qid, {n}.id AS id2, row_number() OVER (PARTITION BY qs.id ORDER BY {fn}({n}.v, qs.v), {n}.id) AS rn FROM qs, {item} WHERE {there}{some}) JOIN qs ON qs.id = qid WHERE rn <= {r.randint(1, 4)} ORDER BY qs.id, rn"
    if k == 13:  # with a keyword search
        w = r.choice(WORDS + ["alpha OR sun", "moon NOT beta"])
        return (f"WITH kw AS (SELECT rowid AS id, row_number() OVER (ORDER BY rank, rowid) AS rn FROM f WHERE f MATCH '{w}' LIMIT 10), "
                f"nn AS (SELECT {n}.id AS id, row_number() OVER (ORDER BY {d}, {n}.id) AS rn FROM {item} WHERE {there}{some} ORDER BY {d}, {n}.id LIMIT 10) "
                "SELECT c.id, round(coalesce(1.0 / (60 + kw.rn), 0) + coalesce(1.0 / (60 + nn.rn), 0), 6) AS s FROM chunks c LEFT JOIN kw ON kw.id = c.id LEFT JOIN nn ON nn.id = c.id "
                "WHERE kw.id IS NOT NULL OR nn.id IS NOT NULL ORDER BY s DESC, c.id LIMIT 8")
    if k == 14:
        w = r.choice(WORDS)
        return f"SELECT {n}.id, round({d}, 4) FROM f JOIN {item} ON {n}.id = f.rowid WHERE f MATCH '{w}' AND {there}{some} ORDER BY {d}, {n}.id{limit(r, True)}"
    if k == 15:
        return f"SELECT b.id, round({fn}(a.v, b.v), 4) FROM chunks a JOIN chunks b ON b.id <> a.id WHERE a.id = {r.randint(1, 60)} AND a.v IS NOT NULL AND b.v IS NOT NULL ORDER BY {fn}(a.v, b.v), b.id{limit(r, True)}"
    if k == 16:
        return f"SELECT count(*), round(min({d}), 4), round(avg({d}), 3) FROM {item} WHERE {d} < {r.choice([0.5, 1.0, 7.0])}{some}"
    return f"SELECT {n}.id FROM {item} WHERE {there}{some} AND {n}.id NOT IN (SELECT id FROM chunks WHERE v IS NOT NULL ORDER BY {fn}(v, {q}), id LIMIT 3) ORDER BY {d}, {n}.id{limit(r, True)}"


def same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) <= 2e-4 + 1e-6 * abs(a)
    return a == b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--file", action="store_true", help="the queries in another process than the tables")
    a = ap.parse_args()
    asked = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        dims = r.choice([3, 8])
        rows = r.choice([20, 300, 1500, 2600])
        s = ["CREATE TABLE docs(id INTEGER PRIMARY KEY, title TEXT, cat INT);", "INSERT INTO docs VALUES " + ", ".join(f"({i}, 'doc {i}', {i % 5})" for i in range(1, 31)) + ";",
             f"CREATE TABLE chunks(id INTEGER PRIMARY KEY, doc INT, lang TEXT, txt TEXT, v VECTOR({dims}));",
             "INSERT INTO chunks VALUES " + ", ".join("(%d, %d, '%s', '%s', %s)" % (i, r.randint(1, 30), r.choice(["en", "en", "de", "fr"]), " ".join(r.choice(WORDS) for _ in range(6)),
                                                      "NULL" if r.random() < 0.05 else f"'{vec(r, dims)}'") for i in range(1, rows + 1)) + ";",
             "CREATE VIRTUAL TABLE f USING fts5(txt, content='chunks', content_rowid='id');", "INSERT INTO f(rowid, txt) SELECT id, txt FROM chunks;",
             f"CREATE TABLE qs(id INTEGER PRIMARY KEY, v VECTOR({dims}));", "INSERT INTO qs(v) VALUES " + ", ".join(f"('{vec(r, dims)}')" for _ in range(5)) + ";"]
        own = [f"CREATE VECTOR INDEX cv ON chunks(v) METRIC {r.choice(['cosine', 'l2'])};", "PRAGMA vector_recall = 1;"] if r.random() < 0.6 else []
        if r.random() < 0.4:
            s.append("CREATE INDEX cd ON chunks(doc);")
        q = [shape(r, dims) + ";" for _ in range(a.queries)]
        db = sqlite3.connect(":memory:")
        db.create_function("vec_distance_cosine", 2, cosine, deterministic=True)
        db.create_function("vec_distance_l2", 2, l2, deterministic=True)
        for x in s:
            db.execute(x)
        with tempfile.TemporaryDirectory() as d:
            path = [os.path.join(d, "v.db")] if a.file else []
            run = lambda sql: subprocess.run([a.bin, "--json"] + path, input="\n".join(sql) + "\n", capture_output=True, text=True)
            p = run(s + own if a.file else s + own + q)
            if a.file:
                p = run(own[1:] + q)
        out = p.stdout.splitlines()[len(own[1:]) if a.file else len(s + own):]
        if len(out) != len(q):
            print("seed %d: %d answers for %d queries\n%s" % (seed, len(out), len(q), p.stderr[:1500]))
            differ += 1
        for x, line in zip(q, out):
            asked += 1
            got = json.loads(line)
            want = [list(w) for w in db.execute(x)]
            g = got.get("rows")
            if g is not None and len(g) == len(want) and all(len(u) == len(v) and all(map(same, u, v)) for u, v in zip(g, want)):
                continue
            differ += 1
            if differ <= 8:
                print("seed %d: %s\n  minidb %s\n  sqlite %s" % (seed, x, line[:400], str(want)[:400]))
    print("%d queries, %d differ" % (asked, differ))
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
