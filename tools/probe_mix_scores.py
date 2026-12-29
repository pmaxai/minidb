#!/usr/bin/env python3
"""The first rows by a distance and other things (`distance - created * 1e-10`,
`distance * CASE lang WHEN 'en' THEN 0.9 ELSE 1 END` …): random such scores,
with columns that may be NULL, over one table and joins, conditions, ASC and
DESC, NULLS FIRST and LAST, ties, LIMIT and OFFSET, with and without a vector
index; each is asked once more with `+ 0 * random()` in the score, which no
bound on the distance stands for (mixcap.c). Both have to give the same rows.

  tools/probe_mix_scores.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N] [--file]"""
import argparse
import json
import os
import random
import subprocess
import sys
import tempfile


def vec(r, dims, centers):
    c = r.choice(centers)
    return "'[%s]'" % ",".join("%.4f" % (x + r.gauss(0, 0.25)) for x in c)


def distance(r, dims, centers, rows, v="c.v"):
    q = vec(r, dims, centers) if r.random() < 0.7 else "(SELECT v FROM c WHERE id = %d)" % r.randint(1, rows)
    a, b = (v, q) if r.random() < 0.8 else (q, v)
    return f"{r.choice(['vec_distance_cosine', 'vec_distance_cosine', 'vec_distance_l2'])}({a}, {b})"


def small(r, joined):
    """A term that is a small number."""
    if joined == "hits" and r.random() < 0.7: return r.choice(["bm25(f)", "rank * 0.1", "f.rank", "bm25(f, 2.0)", "-0.3 * bm25(f)", "rank * c.pos * 0.01"])
    own = ["c.pos * 0.01", "c.w", "abs(c.w) * 0.1", "c.pos / 3 * 0.01", "c.pos % 4 * 0.01", "(c.w > 0.5) * 0.1", "coalesce(c.w, 0.3)", "c.nw * 0.05", "0.02", "(c.pos IN (1, 2)) * 0.1",
           "min(c.nw, 0.3)", "CASE WHEN c.pos = 1 THEN 0.1 WHEN c.pos = 2 THEN 0.05 ELSE 0 END", "CASE WHEN c.pos = 1 THEN 0.1 END", "round(c.nw, 1)", "-c.nw", "c.id * 1e-6"]
    if not joined: return r.choice(own)
    return r.choice(own[:6] + ["d.created * 1e-10", "d.boost", "(d.lang = 'en') * 0.05", "d.created / 86400 * 1e-6", "length(d.lang) * 0.01", "c.pos * d.nb * 0.01", "(d.nb - c.nw) * 0.1", "iif(d.lang = 'de', 0, 0.1)",
                               "(d.lang <> 'fr') * 0.02", "ifnull(d.boost, 0)", "(d.created - 1700000000) / 1e8",
                               "coalesce(d.boost, c.w, 0.1)", "(d.id IS NULL) * 0.2", "length(coalesce(d.lang, '')) * 0.04", "CASE WHEN d.id IS NULL THEN 0.3 ELSE 0 END", "coalesce(d.nb, -0.2)"])


def factor(r, joined):
    own = ["(1 + c.pos * 0.01)", "iif(c.pos > 3, 0.8, 1)", "2", "0.5", "(c.nw + 1)", "c.nw", "(c.w + 1)", "CASE c.pos WHEN 0 THEN 1.1 WHEN 1 THEN 1.05 ELSE 1 END", "(2 - c.nw)", "-1.5"]
    if not joined: return r.choice(own)
    return r.choice(own[:6] + ["CASE d.lang WHEN 'en' THEN 0.9 ELSE 1.1 END", "CASE WHEN d.lang = 'en' AND c.pos < 3 THEN 0.7 ELSE 1 END", "(d.nb + 1)", "d.boost", "(1.0 + d.nb * c.nw)"])


def wide(r, d, joined):
    """A score whose other terms tell more than the distance: no bound on it, but bounds of each row's score."""
    x = r.choice(["c.nw", "c.w", "(c.pos - 5) * 0.4", "c.id % 7", "abs(c.nw - 0.5) * 3", "coalesce(c.w, 2)"] + (["d.nb * 2", "d.boost", "d.created / 1e8"] if joined else []))
    y = r.choice(["2", "-1", "c.nw", "(c.pos - 4)", "0.3", "c.w"])
    k = r.randint(0, 7)
    if k == 0: return f"{d} - 2 * {x}"
    if k == 1: return f"{y} * {d} + {x}"
    if k == 2: return f"0.4 * (1 - {d}) + 0.6 * {x}"
    if k == 3: return f"round({d} * {y}, 2) + {x}"
    if k == 4: return f"CASE WHEN c.pos < 5 THEN {d} * {y} ELSE {x} - {d} END"
    if k == 5: return f"coalesce({d}, 0.5) * {y} - {x}"
    if k == 6: return f"{d} * {y} + {d} * {x}"
    return f"({x} - {d}) / (1 + c.nw)"


def score(r, d, joined, depth=0):
    if r.random() < 0.25: return wide(r, d, joined)
    k = r.randint(0, 13)
    t, p = small(r, joined), factor(r, joined)
    if k < 3: return f"{d} + {t}"
    if k == 3: return f"{d} - {t}"
    if k in (4, 5): return f"{d} * {p}"
    if k == 6: return f"{p} * {d} + {t}"
    if k == 7: return f"{d} / {p}"
    if k == 8: return f"{t} - {d}"
    if k == 9: return f"(1 - {d}) * {p} + {t}"
    if k == 10: return f"CASE WHEN c.pos < 3 THEN {d} * 0.9 ELSE {d} + {t} END"
    if k == 11: return f"round({d}, {r.randint(1, 5)}) + {t}"
    if k == 12: return f"max({d}, {t})"
    return f"0.7 * (1 - {d}) + 0.3 * {t}"


def statement(r, dims, centers, rows):
    joined = r.choice([True, True, True, "hits", "hits", False, False, False])
    d = distance(r, dims, centers, rows)
    s = score(r, d, joined)
    frm = r.choice(["c JOIN d ON d.id = c.doc", "d JOIN c ON c.doc = d.id", "c, d", "c LEFT JOIN d ON d.id = c.doc", "c LEFT JOIN d ON d.id = c.doc", "c LEFT JOIN d ON d.id = c.doc AND d.nb < 0.7"]) if joined else "c"
    w = ["c.doc = d.id"] if frm == "c, d" else []
    if joined == "hits":  # (the rows that a keyword search finds, most of them or few)
        frm = r.choice(["f JOIN c ON c.id = f.rowid JOIN d ON d.id = c.doc", "c JOIN f ON f.rowid = c.id JOIN d ON d.id = c.doc", "d JOIN c ON c.doc = d.id JOIN f ON f.rowid = c.id"])
        w = ["f MATCH '%s'" % r.choice(["often", "often", "half", "half OR rare", "rare", "often NOT half", "seldom OR rare"])]
    for x in ["c.pos < 5", "c.v IS NOT NULL", "c.id > %d" % r.randint(1, rows), "c.doc IN (1, 2, 3, 5, 8, 13, 21)", "c.w IS NOT NULL", "EXISTS (SELECT 1 FROM t WHERE t.doc = c.doc AND t.tag = 'a')"] + (["d.lang = 'en'", "d.nb > 0.3", "d.boost IS NOT NULL"] if joined else []):
        if r.random() < 0.13: w.append(x)
    falls = "1 - vec" in s or f"- {d}" in s or "-1.5" in s
    if r.random() < 0.15: falls = not falls
    order = r.choice([" DESC", " DESC", " DESC", " DESC NULLS FIRST"] if falls else ["", "", "", " NULLS LAST"])
    ties = r.choice(["c.id", "c.id", "c.pos, c.id", "c.id DESC"])
    lim = f"LIMIT {r.choice([1, 5, 10, 10, 20, 40])}{r.choice(['', '', ' OFFSET 7'])}"
    tail = f"FROM {frm}{' WHERE ' + ' AND '.join(w) if w else ''} ORDER BY"
    if r.random() < 0.3:
        return f"SELECT c.id, {s} AS s {tail} s{order}, {ties} {lim}", f"SELECT c.id, {s} AS s {tail} {s} + 0 * random(){order}, {ties} {lim}"
    return f"SELECT c.id, {s} AS s {tail} {s}{order}, {ties} {lim}", f"SELECT c.id, {s} AS s {tail} ({s}) + 0 * random(){order}, {ties} {lim}"


def same(a, b):
    if a is None or b is None: return a is b
    return a == b or (isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) < 1e-9 * (abs(a) + 1))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    ap.add_argument("--file", action="store_true", help="a process for each query, on a file")
    a = ap.parse_args()
    if a.bin.endswith("cold_shell.py"):  # (a PRAGMA is a session's: this has processes of its own)
        a.bin, a.file, a.queries = os.environ.get("MINIDB_BIN") or "./minidb", True, a.queries // 2
    asked = bad = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        rows, dims = a.rows or r.choice([300, 2000, 6000, 9000, 18000, 18000]), r.choice([4, 8, 24, 64])
        centers = [[r.gauss(0, 1) for _ in range(dims)] for _ in range(r.choice([3, 20, 60]))]
        docs = max(5, rows // 5)
        none = r.choice([0, 0, 0.01])
        lost = r.choice([0, 0, 2])  # (documents that are not there)
        num = lambda p: "NULL" if r.random() < p else "%.3f" % r.random()
        nulls = r.choice([0, 0.1])
        setup = ["CREATE TABLE d(id INTEGER PRIMARY KEY, created INT NOT NULL, lang TEXT, boost REAL, nb REAL NOT NULL)",
                 "INSERT INTO d VALUES " + ", ".join(f"({x}, {1700000000 + r.randint(0, 90000000)}, {r.choice(['NULL'] if r.random() < nulls else [chr(39) + l + chr(39) for l in ('en', 'de', 'fr')])}, {num(nulls)}, {num(0)})" for x in range(1, docs + 1)),
                 f"CREATE TABLE c(id INTEGER PRIMARY KEY, doc INT, pos INT, w REAL, nw REAL NOT NULL, v VECTOR({dims}))", "CREATE TABLE t(doc INT, tag TEXT)",
                 "INSERT INTO t VALUES " + ", ".join(f"({r.randint(1, docs)}, '{r.choice('abc')}')" for _ in range(docs))]
        for at in range(1, rows + 1, 1000):
            setup.append("INSERT INTO c VALUES " + ", ".join(f"({x}, {r.randint(1, docs + lost)}, {r.randint(0, 9)}, {num(nulls)}, {num(0)}, {'NULL' if r.random() < none else vec(r, dims, centers)})" for x in range(at, min(at + 1000, rows + 1))))
        if r.random() < 0.7: setup.append("CREATE INDEX c_doc ON c(doc)")
        setup += ["CREATE VIRTUAL TABLE f USING fts5(body)"]
        words = lambda: " ".join(w for w, p in (("often", 0.95), ("often", 0.2), ("half", 0.5), ("seldom", 0.05), ("rare", 0.004), ("rest", 0.7)) if r.random() < p)
        for at in range(1, rows + 1, 1000):
            setup.append("INSERT INTO f(rowid, body) VALUES " + ", ".join(f"({x}, '{words()}')" for x in range(at, min(at + 1000, rows + 1))))
        if r.random() < 0.7: setup.append(f"CREATE VECTOR INDEX c_v ON c(v) METRIC {r.choice(['cosine', 'cosine', 'l2'])}{r.choice([' USING ivf_rank', ' USING ivf_est', ''])}")
        qs = [statement(r, dims, centers, rows) for _ in range(a.queries)]
        exact = "PRAGMA vector_recall = %s" % r.choice([0.95, 1])  # (scores are exact whatever the target is)
        ask = lambda sql, db: subprocess.run([a.bin, "--json"] + db, input=";\n".join(sql) + ";\n", capture_output=True, text=True)
        with tempfile.TemporaryDirectory() as tmp:
            if a.file:
                db = [os.path.join(tmp, "x.db")]
                p = ask(setup, db)
                out = [x for q in qs for x in ask([exact, q[0]], db).stdout.splitlines()[1:] + ask([exact, q[1]], db).stdout.splitlines()[1:]]
            else:
                p = ask(setup + [exact] + [x for q in qs for x in q], [])
                out = p.stdout.splitlines()[len(setup) + 1:]
        if len(out) != 2 * len(qs):
            print("round %d: %d answers for %d queries\n%s" % (i, len(out), 2 * len(qs), p.stderr[:3000]))
            bad += 1
        for q, x, y in zip(qs, out[::2], out[1::2]):
            asked += 1
            g, w = json.loads(x), json.loads(y)
            if g["ok"] and w["ok"] and len(g["rows"]) == len(w["rows"]) and all(same(u, v) for e, f in zip(g["rows"], w["rows"]) for u, v in zip(e, f)): continue
            if not g["ok"] and not w["ok"]: continue
            bad += 1
            if bad <= 4: print("round %d (%d rows, %d numbers): %s\n  %s\n  %s" % (i, rows, dims, q[0], x[:500], y[:500]))
    print("%d queries, %d differ" % (asked, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
