#!/usr/bin/env python3
"""Compares `t MATCH q` row sets of minidb with SQLite's FTS5 on random
rows and random queries (words, phrases, +, prefix *, ^, NEAR, column
filters, AND/OR/NOT, brackets, some broken queries).

usage: tools/fts_matchdiff.py [--bin ./minidb] [--rows 60] [--queries 400]
       [--seed 1] [--tokenize 'unicode61']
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
    a = ap.parse_args()
    rng = random.Random(a.seed)
    rows = [(i + 1, rand_text(rng), rand_text(rng)) for i in range(a.rows)]
    queries = [broken(rng, rand_query(rng)) for _ in range(a.queries)]
    create = "CREATE VIRTUAL TABLE t USING fts5(x, y, tokenize = '%s')" % a.tokenize.replace("'", "''")
    db = sqlite3.connect(":memory:")
    db.execute(create)
    db.executemany("INSERT INTO t(rowid, x, y) VALUES (?, ?, ?)", rows)
    want = []
    for q in queries:
        try:
            want.append(sorted(r for (r,) in db.execute("SELECT rowid FROM t WHERE t MATCH ?", (q,))))
        except sqlite3.Error:
            want.append("error")

    def lit(s):
        return "'" + s.replace("'", "''") + "'"

    sql = [create + ";"]
    for r in rows:
        sql.append("INSERT INTO t(rowid, x, y) VALUES (%d, %s, %s);" % (r[0], lit(r[1]), lit(r[2])))
    for q in queries:
        sql.append("SELECT rowid FROM t WHERE t MATCH %s ORDER BY rowid;" % lit(q))
    out = subprocess.run([a.bin, "--json"], input="\n".join(sql) + "\n", capture_output=True, text=True)
    lines = out.stdout.splitlines()[1 + len(rows):]
    bad = 0
    for q, w, line in zip(queries, want, lines):
        res = json.loads(line)
        got = [r[0] for r in res["rows"]] if res.get("ok") else "error"
        if got != w:
            bad += 1
            if bad <= 15:
                print("query %r: minidb %s, sqlite %s" % (q, got, w))
    if len(lines) != len(queries):
        print("minidb printed %d results for %d queries" % (len(lines), len(queries)))
        bad += 1
    errs = sum(1 for w in want if w == "error")
    print("%d queries (%d errors in sqlite), %d differ" % (len(queries), errs, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
