#!/usr/bin/env python3
"""RIGHT and FULL JOINs of two and three small tables with random indexes,
against sqlite3, the order of rows included: which index each table is read by
(joincost.c plans them in the order they are written), and by which one those
without a partner are found in the end (covering.c `unmatched_order`). With
conditions in ON and WHERE, columns that an index holds or not, LIMIT, ORDER BY
with equal rows, groups.

  tools/probe_right_order.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INDEXES = ["x", "y", "x, y", "y, s", "s", "y, x", "x DESC"]


def tables(r):
    many = r.choice([5, 12, 25, 60])
    sql = []
    for t in "abc":
        rows = [f"({r.choice(['NULL'] + [str(r.randrange(12))] * 9)}, {r.randrange(12)}, '{r.choice('klmnop')}{r.randrange(4)}')" for _ in range(r.choice([many, many, 4]))]
        sql += [f"CREATE TABLE {t}(id INTEGER PRIMARY KEY, x INT, y INT, s TEXT)", f"INSERT INTO {t}(x, y, s) VALUES {', '.join(rows)}"]
        sql += [f"CREATE INDEX {t}{i} ON {t}({k})" for i, k in enumerate(r.sample(INDEXES, r.choice([0, 1, 1, 2])))]
    return sql


def query(r):
    column = lambda t: f"{t}.{r.choice(['x', 'x', 'y', 'id', 'y'])}"
    on = lambda u, v: f"{column(u)} {r.choice(['=', '=', '=', '=', '<', '>='])} {column(v)}" if r.random() < 0.8 else f"{v}.s = {u}.s"
    more = lambda t: r.choice(["", "", "", f" AND {t}.x > {r.randrange(12)}"])
    join = r.choice(["RIGHT JOIN", "RIGHT JOIN", "FULL JOIN"])
    if r.random() < 0.6:
        ts, frm = "ab", f"a {join} b ON {on('a', 'b')}{more(r.choice('ab'))}"
    else:
        ts, frm = "abc", f"a {r.choice(['JOIN', 'LEFT JOIN'])} b ON {on('a', 'b')} {join} c ON {on(r.choice('ab'), 'c')}{more('c')}"
    last = ts[-1]
    where = r.choice(["", "", "", "", f" WHERE {last}.y > {r.randrange(12)}", " WHERE a.id IS NULL", f" WHERE {last}.id > {r.randrange(12)}", f" WHERE {last}.x = {r.randrange(12)}"])
    if r.random() < 0.12:
        return f"SELECT b.y, count(*), count(a.id), group_concat(b.id) FROM {frm}{where} GROUP BY b.y{r.choice(['', ' LIMIT 4', ' ORDER BY 2'])}"
    what = r.choice(["*", ", ".join(t + ".id" for t in ts), ", ".join(f"{t}.{r.choice(['id', 'x', 'y', 's'])}" for t in ts), ", ".join(f"{t}.{r.choice(['id', 'x', 'y'])}" for t in ts + last)])
    end = r.choice(["", "", "", " LIMIT 5", " LIMIT 4 OFFSET 2", " ORDER BY b.y", " ORDER BY a.x DESC", " ORDER BY 1 LIMIT 5", " ORDER BY 2, 1 DESC"])
    return f"SELECT {what} FROM {frm}{where}{end}"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=60)
    p.add_argument("--queries", type=int, default=20)
    p.add_argument("--seed", type=int, default=1)
    a = p.parse_args()
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load = tables(r)
        queries = [query(r) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + queries) + ";\n", capture_output=True, text=True)
        lines = out.stdout.splitlines()[len(load):]
        if out.returncode or len(lines) != len(queries):
            print(f"seed {seed}: exit {out.returncode}, {len(lines)} answers\n{out.stderr[-2000:]}")
            differ += 1
            continue
        lite = sqlite3.connect(":memory:")
        for s in load:
            lite.execute(s)
        for q, line in zip(queries, lines):
            total += 1
            want = [list(x) for x in lite.execute(q)]
            got = json.loads(line).get("rows", line)
            if got != want:
                differ += 1
                if differ < 4:
                    print(f"seed {seed}: {'; '.join(x for x in load if 'INDEX' in x)}\n  {q}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")
    print(f"{total} queries, {differ} differ")
    return 1 if differ else 0


if __name__ == "__main__":
    raise SystemExit(main())
