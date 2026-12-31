#!/usr/bin/env python3
"""group_concat(DISTINCT x), json_group_array(DISTINCT x) and the like without
GROUP BY, on tables of 5 to 300 rows with random indexes: the order of the
values shows how the rows were read (joinwant.c `want_distinct`: SQLite wants
them sorted by x), against Python's sqlite3. Exit 1 on a difference.

    tools/probe_distinct_calls.py [--bin B] [--seed S] [--rounds N] [--show N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INDEXES = ["t(a)", "t(b)", "t(s)", "t(a, b)", "t(s, a)", "t(b DESC)", "t(s COLLATE NOCASE)", "t(lower(s))", "t(a) WHERE b > 3", "u(a)", "u(c)", "t(s, b, a)"]
WHERE = ["", "", " WHERE t.b > 3", " WHERE t.a = 4", " WHERE s > 'b'", " WHERE t.a IN (1, 3)", " WHERE t.id < 20", " WHERE t.a IS NOT NULL", " WHERE lower(s) > 'a2'"]
CALLS = ["group_concat(DISTINCT %s)"] * 4 + ["group_concat(DISTINCT %s) || ''", "json_group_array(DISTINCT %s)", "group_concat(DISTINCT %s), count(*)", "group_concat(DISTINCT %s), max(b)", "b, group_concat(DISTINCT %s)",
                                             "group_concat(DISTINCT %s) FILTER (WHERE b > 2)", "json_group_array(DISTINCT %s) FILTER (WHERE b > 2)"]


def tables(r):
    n = r.choice([5, 30, 300])
    a = lambda: r.choice(["NULL"] + [r.randrange(9)] * 5)
    out = ["CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT, s TEXT, w TEXT, q TEXT%s UNIQUE)" % r.choice(["", " NOT NULL"]), "CREATE TABLE u(id INTEGER PRIMARY KEY, a INT, c TEXT)",
           "INSERT INTO t VALUES " + ", ".join(f"({i}, {a()}, {r.randrange(20)}, '{r.choice('abcA')}{r.randrange(4)}', '{'x' * r.randrange(9)}', '{r.choice('kqx')}{i * 7919 % 10007}')" for i in r.sample(range(1, 2 * n), n)),
           "INSERT INTO u VALUES " + ", ".join(f"({i}, {r.randrange(9)}, '{r.choice('pqr')}')" for i in range(1, r.choice([3, 12])))]
    return out + [f"CREATE INDEX i{i} ON {r.choice(INDEXES)}" for i in range(r.choice([0, 1, 2, 3]))]


def query(r):
    x = r.choice(["t.a", "b", "s", "lower(s)", "t.a", "s", "t.a + b", "s COLLATE NOCASE", "w", "t.id", "t.rowid", "q", "q COLLATE NOCASE", "t.id + 1"])
    join = f" JOIN u ON u.a = t.{r.choice(['a', 'b', 'id'])}" if r.random() < 0.2 else ""
    return f"SELECT {r.choice(CALLS) % x} FROM t{join}{r.choice(WHERE)}"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--rounds", type=int, default=200)
    p.add_argument("--show", type=int, default=5)
    a = p.parse_args()
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load, queries = tables(r), [query(r) for _ in range(12)]
        db = sqlite3.connect(":memory:")
        for s in load:
            db.execute(s)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + queries) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for q, line in zip(queries, out + ["{}"] * (len(queries) - len(out))):
            total += 1
            want, got = [list(x) for x in db.execute(q)], json.loads(line)
            if got.get("rows") != want:
                differ += 1
                if differ <= a.show:
                    print(f"seed {seed}: {'; '.join(s for s in load if 'INDEX' in s)}\n  {q}\n  minidb  {str(got.get('rows', got))[:200]}\n  sqlite3 {str(want)[:200]}")
    print(f"{total} queries, {differ} differ")
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
