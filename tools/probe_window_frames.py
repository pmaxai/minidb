#!/usr/bin/env python3
"""Aggregates and value functions over window frames that move on (ROWS,
RANGE, GROUPS with offsets, EXCLUDE; keys and values of mixed types, integer
overflow) against sqlite3, compared to the last bit: sums that differ only
there are counted apart (SQLite also adds and takes back rows between two
frames). Exit 1 on a wrong value.

usage: tools/probe_window_frames.py [--bin B] [--seed S] [--rounds N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def tables(r):
    val = lambda: r.choice(["NULL", str(r.randint(-5, 9)), repr(round(r.uniform(-3, 3), r.choice([1, 3]))), repr(r.random()), "1e18",
                            "9223372036854775807" if r.random() < .05 else "2", "'x'" if r.random() < .1 else "'3'"])
    key = lambda: r.choice(["NULL", "'a'", "'b'", "x'01'"] + [str(r.randint(0, 9)), str(r.randint(0, 90) / 4)] * 6)
    return ["CREATE TABLE t(id INTEGER PRIMARY KEY, k, p INT, v, w REAL, s TEXT)",
            "INSERT INTO t VALUES " + ",".join("(%d,%s,%d,%s,%r,'%s')" % (i, key(), r.randint(0, 3), val(), r.random(), r.choice(["a", "A", "b", "10", "9"]))
                                               for i in range(1, r.choice([5, 40, 200]) + 1))]


def query(r):
    f = r.choice(["sum(w)", "avg(w)", "total(w)", "sum(id)", "avg(v)", "sum(v)", "total(v)", "count(v)", "count(*)", "min(v)", "max(v)", "min(s)", "max(s COLLATE NOCASE)",
                  "group_concat(id)", "first_value(id)", "last_value(id)", "nth_value(id, 2)"])
    kind = r.choice(["ROWS", "ROWS", "RANGE", "GROUPS"])
    off = lambda: str(r.choice([0, 1, 2, 5])) if kind != "RANGE" or r.random() < .7 else "1.5"
    a = r.choice(["UNBOUNDED PRECEDING", "CURRENT ROW", off() + " PRECEDING", off() + " FOLLOWING", off() + " PRECEDING"])
    z = r.choice(["UNBOUNDED FOLLOWING", "CURRENT ROW", off() + " PRECEDING", off() + " FOLLOWING", off() + " FOLLOWING"])
    o = r.choice(["k", "k DESC", "k NULLS LAST", "k DESC NULLS FIRST"]) if kind != "ROWS" else r.choice(["id", "id DESC", "k, id"])
    return "SELECT id, %s OVER (%sORDER BY %s %s BETWEEN %s AND %s%s) FROM t ORDER BY id" % (
        f, r.choice(["", "PARTITION BY p "]), o, kind, a, z, r.choice(["", "", "", " EXCLUDE CURRENT ROW", " EXCLUDE TIES"]))


def near(got, want):
    number = lambda v: isinstance(v, (int, float))
    return got is not None and not isinstance(want, str) and len(got) == len(want) and all(
        x[0] == y[0] and (x[1] == y[1] or (number(x[1]) and number(y[1]) and abs(x[1] - y[1]) <= 1e-9 * max(1, abs(x[1])))) for x, y in zip(got, want))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    a = ap.parse_args()
    total = wrong = bits = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        start, qs = tables(r), [query(r) for _ in range(30)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(start + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(start):]
        db = sqlite3.connect(":memory:")
        for s in start:
            db.execute(s)
        for q, line in zip(qs, out):
            total += 1
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            got = json.loads(line).get("rows")
            if got == want or (got is None and isinstance(want, str)):
                continue
            over = "integer overflow" in line or want == "integer overflow"
            if over and (got is None) != isinstance(want, str) and " PRECEDING AND 1.5 PRECEDING" in q:
                bits += 1  # (of an empty frame's sum: whether a REAL had been in it before)
                continue
            if near(got, want):
                bits += 1
                continue
            wrong += 1
            if wrong <= 5:
                print("WRONG seed %d: %s\n  %s" % (seed, q, [(x, y) for x, y in zip(got or [], want) if x != y][:3] or (str(got)[:100], str(want)[:200])))
    print("%d queries, %d wrong, %d differ in the last bits" % (total, wrong, bits))
    sys.exit(1 if wrong or total < a.rounds * 30 else 0)


if __name__ == "__main__":
    main()
