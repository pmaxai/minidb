#!/usr/bin/env python3
"""Compares `t MATCH q` row sets of minidb with SQLite's FTS5 on random
rows and random queries (words, phrases, +, prefix *, ^, NEAR, column
filters, AND/OR/NOT, brackets, some broken queries).

usage: tools/fts_matchdiff.py [--bin ./minidb] [--rows 60] [--queries 400]
       [--seed 1] [--tokenize 'unicode61'] [--bm25]
--bm25 also compares bm25(t), bm25(t, w1, w2) with random weights,
rank and highlight() of both columns per row (and uses `x MATCH q` for some queries); scores must agree
to 1e-12 relative, and the number of bit-equal scores is printed.
Prints mismatches and a summary; exit 1 if any differ."""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

WORDS = ["a", "b", "c", "ab", "abc", "bc", "ca", "d", "Été", "ete", "x1", "near"]


def rand_text(rng):
    return " ".join(rng.choice(WORDS) for _ in range(rng.randint(0, 7)))


def rand_word(rng):
    w = rng.choice(WORDS[:8])
    return w + "*" if rng.random() < 0.15 else w


def rand_phrase(rng):
    r = rng.random()
    if r < 0.05:
        return rng.choice(['""', '"."', '"- ,"'])  # phrases without tokens
    if r < 0.6:
        return rand_word(rng)
    if r < 0.8:
        return '"' + " ".join(rng.choice(WORDS[:8]) for _ in range(rng.randint(1, 3))) + '"'
    return " + ".join(rand_word(rng) for _ in range(2))


def rand_cnear(rng, cols):
    r = rng.random()
    if r < 0.12:
        body = "NEAR(" + " ".join(rand_phrase(rng) for _ in range(rng.randint(1, 3)))
        if rng.random() < 0.5:
            body += ", %d" % rng.randint(0, 4)
        body += ")"
    elif r < 0.2:
        body = "^" + rand_phrase(rng)
    else:
        body = rand_phrase(rng)
    if rng.random() < 0.15:
        body = rng.choice(["x", "y", "{x y}", "-x", "-{y}"]) + ":" + body
    return body


def rand_query(rng, depth=0):
    r = rng.random()
    if depth < 3 and r < 0.35:
        op = rng.choice(["AND", "OR", "NOT"])
        return rand_query(rng, depth + 1) + " " + op + " " + rand_query(rng, depth + 1)
    if depth < 3 and r < 0.45:
        pre = rng.choice(["", "", "x:", "-y:"])
        return pre + "(" + rand_query(rng, depth + 1) + ")"
    return " ".join(rand_cnear(rng, None) for _ in range(rng.randint(1, 3)))


def broken(rng, q):
    if rng.random() < 0.9:
        return q
    i = rng.randint(0, len(q))
    return q[:i] + rng.choice(["(", ")", "OR", "\"", "*", ":", "NOT", "."]) + q[i:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rows", type=int, default=60)
    ap.add_argument("--queries", type=int, default=400)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--tokenize", default="unicode61")
    ap.add_argument("--bm25", action="store_true")
    a = ap.parse_args()
    rng = random.Random(a.seed)
    rows = [(i + 1, rand_text(rng), rand_text(rng)) for i in range(a.rows)]
    queries = [broken(rng, rand_query(rng)) for _ in range(a.queries)]
    selects = []
    for _ in queries:
        if not a.bm25:
            selects.append("SELECT rowid FROM t WHERE t MATCH ? ORDER BY rowid")
            continue
        w = [rng.choice(["1", "0.5", "2.25", "3", "0", "-1", "NULL", "'2x'"]) for _ in range(2)]
        lhs = "x" if rng.random() < 0.2 else "t"
        selects.append("SELECT rowid, bm25(t), bm25(t, %s, %s), rank, highlight(t, 0, '[', ']'), "
                       "highlight(t, 1, '<b>', NULL) FROM t WHERE %s MATCH ? ORDER BY rowid" % (w[0], w[1], lhs))
    create = "CREATE VIRTUAL TABLE t USING fts5(x, y, tokenize = '%s')" % a.tokenize.replace("'", "''")
    db = sqlite3.connect(":memory:")
    db.execute(create)
    db.executemany("INSERT INTO t(rowid, x, y) VALUES (?, ?, ?)", rows)
    want = []
    for q, sel in zip(queries, selects):
        try:
            want.append([list(r) if a.bm25 else r[0] for r in db.execute(sel, (q,))])
        except sqlite3.Error:
            want.append("error")

    def lit(s):
        return "'" + s.replace("'", "''") + "'"

    sql = [create + ";"]
    for r in rows:
        sql.append("INSERT INTO t(rowid, x, y) VALUES (%d, %s, %s);" % (r[0], lit(r[1]), lit(r[2])))
    for q, sel in zip(queries, selects):
        sql.append(sel.replace("?", lit(q)) + ";")
    out = subprocess.run([a.bin, "--json"], input="\n".join(sql) + "\n", capture_output=True, text=True)
    lines = out.stdout.splitlines()[1 + len(rows):]
    bad = 0
    exact = scores = 0

    def same(g, w):
        nonlocal exact, scores
        if not a.bm25 or g == "error" or w == "error" or len(g) != len(w):
            return g == w
        for gr, wr in zip(g, w):
            if gr[0] != wr[0]:
                return False
            for gv, wv in zip(gr[1:], wr[1:]):
                if isinstance(gv, str) or isinstance(wv, str):
                    if gv != wv:
                        return False
                    continue
                scores += 1
                if gv == wv:
                    exact += 1
                elif gv is None or wv is None or abs(gv - wv) > 1e-12 * max(abs(wv), 1e-300):
                    return False
        return True

    for q, w, line in zip(queries, want, lines):
        res = json.loads(line)
        got = ([r if a.bm25 else r[0] for r in res["rows"]]) if res.get("ok") else "error"
        if not same(got, w):
            bad += 1
            if bad <= 15:
                print("query %r: minidb %s, sqlite %s" % (q, got, w))
    if len(lines) != len(queries):
        print("minidb printed %d results for %d queries" % (len(lines), len(queries)))
        bad += 1
    errs = sum(1 for w in want if w == "error")
    print("%d queries (%d errors in sqlite), %d differ" % (len(queries), errs, bad))
    if a.bm25:
        print("%d scores, %d bit-equal" % (scores, exact))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
