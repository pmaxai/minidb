#!/usr/bin/env python3
"""One-table aggregates, without and with GROUP BY, must give SQLite's
answers, with and without the filter_scan column copies: random
aggregate queries over a 6000-row table with indexes, NULLs, integers,
reals and a few texts and blobs in the numeric columns, texts with long
shared prefixes and NUL bytes (also as GROUP BY keys; one or two keys), run by minidb (default and
MINIDB_FILTER_SCAN=rows) and sqlite3. GROUP BY queries run twice (the
copies are built when a query wants them the second time); those with a
bare column are compared with the rows path only. Exit 1 if any answer
differs.
Usage: tools/probe_colagg.py [--bin ./minidb] [--seed S] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--queries", type=int, default=400)
a = ap.parse_args()
rng = random.Random(a.seed)


def val(i):
    r = rng.random()
    if r < 0.08:
        return None
    if r < 0.10:
        return rng.choice(["'t%d'" % i, "x'0102'", "'12'", "'3.5'"])
    if r < 0.55:
        return str(rng.randint(-50, 1000))
    return repr(round(rng.uniform(-100, 1500), 3))


def text(i):
    r = rng.random()
    if r < 0.05:
        return "NULL"
    if r < 0.1:
        return rng.choice(["''", "'aaaa'", "'aaaa' || x'00'", "'aaaa' || x'00' || 'b'", "'aaaaaaaa'", "12", "3.5"])
    if r < 0.5:
        return "'aaaaaaaa%d'" % rng.randint(0, 3000)
    return "'%s%d'" % (rng.choice(["b", "ab", "zz", "é", "aaaab"]), rng.randint(0, 99))


rows = []
for i in range(1, 6001):
    w = text(i)
    rows.append((i, val(i), val(i), str(i % 37), "'n%d'" % (i % 101), str(i % 23 - 11), text(i),
                 "'aaaaaaaa'" if w == "NULL" else w))
setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b REAL, g INTEGER, s TEXT, h INTEGER, u TEXT, w TEXT);"]
for k in range(0, len(rows), 500):
    part = rows[k:k + 500]
    setup.append("INSERT INTO t VALUES " + ", ".join("(%d, %s, %s, %s, %s, %s, %s, %s)" % (r[0], r[1] or "NULL", r[2] or "NULL",
                                                                                        r[3], r[4], r[5], r[6], r[7])
                                                    for r in part) + ";")
setup += ["CREATE INDEX t_a ON t (a);", "CREATE INDEX t_b ON t (b);", "CREATE INDEX t_g ON t (g);"]

AGGS = ["count(*)", "count(a)", "sum(a)", "total(b)", "avg(b)", "min(a)", "max(b)", "sum(g)", "min(g + a)",
        "max(a * 2)", "count(DISTINCT g)", "sum(DISTINCT a)", "avg(a + b)", "total(a) - sum(g)"]


def cond():
    col = rng.choice(["a", "b", "g", "h"])  # (h has no index: the scan filters on its column copy)
    x = rng.randint(-60, 1100)
    return rng.choice([f"{col} BETWEEN {x} AND {x + rng.randint(0, 300)}", f"{col} > {x}", f"{col} <= {x}",
                       f"{col} = {x % 37}", f"{col} IS NULL", f"{col} IS NOT NULL", f"{col} < {x} OR g = 3",
                       f"{col} >= {x} AND g < 20", f"{col} != {x}"])


GAGGS = ["count(*)", "count(u)", "min(u)", "max(u)", "sum(b)", "avg(h)", "total(a)", "min(a)", "max(b)", "sum(h)",
         "count(DISTINCT g)", "max(s)", "min(h)", "group_concat(g)", "avg(a)", "count(a)"]
KEYS = ["g", "g % 7", "g / 5", "g % 1", "id % 13", "a % 4", "s", "h % 5", "h / 4", "h % 70000", "h", "id / 50", "u", "w"]
qs = []
bare = set()
for _ in range(a.queries):
    if rng.random() < 0.5:
        sel = ", ".join(rng.sample(AGGS, rng.randint(1, 4)))
        w = "" if rng.random() < 0.15 else " WHERE " + cond()
        tail = rng.choice(["", "", " HAVING count(*) > 10", " LIMIT 1", " ORDER BY 1"])
        qs.append(f"SELECT {sel} FROM t{w}{tail};")
        continue
    key = rng.choice(KEYS + ["g, h % 3", "h / 4, id % 5", "g % 7, g % 5", "h, g", "s, g", "h % 70000, g / 3"])
    sel = [key] + rng.sample(GAGGS, rng.randint(0, 3))
    if rng.random() < 0.2:
        sel.append(rng.choice(["id", "u", "b"]))
    w = rng.choice(["", "", "", f" WHERE id BETWEEN {rng.randint(1, 3000)} AND {rng.randint(3000, 6500)}",
                    f" WHERE g = {rng.randint(0, 36)}", " WHERE h > 0", f" WHERE g < {rng.randint(0, 40)}",
                    f" WHERE h <> {rng.randint(-11, 11)}", f" WHERE h >= {rng.randint(-11, 11)} AND h < 9",
                    f" WHERE h > {rng.randint(-11, 11)} AND u > 'b'"])
    tail = rng.choice(["", "", " HAVING count(*) > 3", " ORDER BY 2 DESC", f" ORDER BY {key} DESC LIMIT 5"])
    q = f"SELECT {', '.join(sel)} FROM t{w} GROUP BY {key}{tail};"
    if sel[-1] in ("id", "u", "b") and sel[-1] != key:
        bare.add(q)
    qs += [q, q]

def run(env):
    e = dict(os.environ)
    e.update(env)
    out = subprocess.run([a.bin, "--json"], input="\n".join(setup + qs) + "\n", capture_output=True, text=True, env=e)
    return out.stdout.splitlines()[len(setup):]

got = run({})
ref = run({"MINIDB_FILTER_SCAN": "rows"})
db = sqlite3.connect(":memory:")
for st in setup:
    db.execute(st)


def close(x, y):
    if isinstance(y, bytes):
        return isinstance(x, dict) and x.get("blob", "").lower() == y.hex()
    if isinstance(x, float) or isinstance(y, float):
        if x is None or y is None:
            return x == y
        return abs(x - y) <= 1e-9 * max(1.0, abs(x))
    return x == y


bad = rows_bad = 0
for q, g, r in zip(qs, got, ref):
    if g != r:
        bad += 1
        rows_bad += 1
        if bad <= 5:
            print("ROWS-PATH DIFF", q, "\n  columns:", g[:200], "\n  rows:   ", r[:200])
        continue
    if q in bare:  # which row a bare column takes: compared with the rows path only
        continue
    try:
        want = [list(x) for x in db.execute(q)]
    except sqlite3.Error as ex:
        if json.loads(g).get("ok"):
            bad += 1
            print("SQLITE ERROR", q, ex)
        continue
    gj = json.loads(g)
    rows_g = gj.get("rows")
    if rows_g is not None and "ORDER BY" not in q and "GROUP BY" in q:
        rows_g, want = sorted(rows_g, key=repr), sorted(want, key=repr)
    if rows_g is not None and "group_concat" in q:  # (the rows of a table this large come in any order)
        parts = lambda rows: [[",".join(sorted(v.split(","))) if isinstance(v, str) else v for v in x] for x in rows]
        rows_g, want = sorted(parts(rows_g), key=repr), sorted(parts(want), key=repr)  # (nor may ORDER BY them)
    if rows_g is None or len(rows_g) != len(want) or not all(
            len(x) == len(y) and all(close(u, v) for u, v in zip(x, y)) for x, y in zip(rows_g, want)):
        bad += 1
        if bad <= 5:
            print("SQLITE DIFF", q, "\n  minidb:", g[:200], "\n  sqlite:", want)
print(f"{len(qs)} queries, {bad} differ ({rows_bad} from MINIDB_FILTER_SCAN=rows)")
sys.exit(1 if bad else 0)
