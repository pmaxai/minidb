#!/usr/bin/env python3
"""highlight() and snippet() against sqlite3's: random texts, queries,
columns, lengths and tokenizers. Prints the first differences.

    python3 tools/fts_textdiff.py [--seed N] [--rounds N] [--bin ./minidb]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = ["one", "two", "three", "four", "red", "Red", "réd", "blue", "a", "bb", "x1", "日本", "naïve", "stop"]
GAPS = [" ", " ", " ", " ", ". ", ": ", ".", ", ", "  ", ".\n", " - ", "\t", "; "]


def q(s):
    return "NULL" if s is None else "'" + s.replace("'", "''") + "'"


def text(rnd, longest):
    if rnd.random() < 0.06:
        return None
    n = rnd.choice([0, 1, 2, 5, 10, 20, longest])
    out = rnd.choice(["", "", " ", ". "])
    for _ in range(rnd.randint(0, n)):
        out += rnd.choice(WORDS) + rnd.choice(GAPS)
    return out if rnd.random() < 0.5 else out.rstrip()


def phrase(rnd):
    w = " ".join(rnd.choice(WORDS) for _ in range(rnd.choice([1, 1, 1, 2, 3])))
    return '"%s"%s' % (w, rnd.choice(["", "", "", " *"]))


def query(rnd, depth=2):
    k = rnd.random()
    if depth == 0 or k < 0.35:
        return phrase(rnd)
    if k < 0.45:
        return "NEAR(%s %s, %d)" % (phrase(rnd), phrase(rnd), rnd.choice([1, 3, 10]))
    if k < 0.52:
        return "%s: %s" % (rnd.choice("ab"), phrase(rnd))
    if k < 0.56:
        return "^" + phrase(rnd)
    return "(%s %s %s)" % (query(rnd, depth - 1), rnd.choice(["AND", "OR", "OR", "NOT"]), query(rnd, depth - 1))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    a = ap.parse_args()
    total = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        rnd = random.Random(seed)
        opts = rnd.choice(["", "", ", tokenize='trigram'", ", tokenize='unicode61 remove_diacritics 0'"])
        cols = rnd.choice(["a, b", "a, b", "a, b UNINDEXED"])
        setup = ["CREATE VIRTUAL TABLE f USING fts5(%s%s)" % (cols, opts)]
        for _ in range(rnd.choice([3, 12])):
            setup.append("INSERT INTO f VALUES (%s, %s)" % (q(text(rnd, 80)), q(text(rnd, 30))))
        tests = []
        for _ in range(40):
            mk = rnd.choice([("[", "]", ".."), ("<b>", "</b>", "…"), ("", "|", "")])
            col = rnd.choice([-1, -1, 0, 1])
            fn = ("snippet(f, %d, %s, %s, %s, %d)" % (col, *map(q, mk), rnd.choice([1, 2, 3, 5, 8, 15, 64]))
                  if rnd.random() < 0.8 else "highlight(f, %d, %s, %s)" % (max(col, 0), q(mk[0]), q(mk[1])))
            # (snippet() without a MATCH fails with "out of memory" in SQLite)
            where = " WHERE f MATCH %s" % q(query(rnd)) if fn[0] == "s" or rnd.random() < 0.95 else ""
            tests.append("SELECT rowid, %s FROM f%s ORDER BY rowid" % (fn, where))
        con = sqlite3.connect(":memory:")
        for s in setup:
            con.execute(s)
        r = subprocess.run([a.bin, "--json"], input=";\n".join(setup + tests).encode() + b";\n",
                           stdout=subprocess.PIPE, check=False)
        lines = r.stdout.decode().splitlines()[len(setup):]
        for t, line in zip(tests, lines):
            total += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in con.execute(t).fetchall()]
            except sqlite3.Error as e:
                want = "error: %s" % e
            have = got["rows"] if got["ok"] else "error: " + got["error"]["message"]
            if want != have and not (isinstance(want, str) and isinstance(have, str)):
                bad += 1
                if bad <= 5:
                    print("seed %d\n%s;\n  sqlite: %s\n  minidb: %s" % (seed, t, want, have))
                    if isinstance(want, list) and isinstance(have, list):
                        for x, y in zip(want, have):
                            if x != y:
                                print("   row %s\n    %r\n    %r" % (x[0], x[1], y[1]))
                                print("   ", [s for i, s in enumerate(setup) if i == x[0]])
                                break
        if len(lines) != len(tests):
            print("seed %d: %d answers for %d statements" % (seed, len(lines), len(tests)))
            bad += 1
    print("%d queries, %d differ" % (total, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
