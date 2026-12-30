#!/usr/bin/env python3
"""Rows a condition turns away while they pass by from the file, against sqlite3.

A pass over a table in the file tests simple comparisons, the sides of an
OR and the values of a list before it copies a row's texts (cold_stream.c).
Here is a table of 4500 to 9000 rows with columns of all affinities holding
values of all kinds (texts of numbers, reals of integers, large integers,
NULLs, long texts, names in two collations), and random conditions of such
terms joined by AND, OR and NOT, with lists, casts, columns on either side and
others; half the time without an index. Each query runs in a process
of its own, some columns read, all, or none. Also pages of rows behind bounds
on the rowid, found by their places in the tree.

  tools/probe_cold_where.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
COLS = ["i", "r", "n", "t", "c", "u", "b"]
DECL = "id INTEGER PRIMARY KEY, i INTEGER, r REAL, n NUMERIC, t TEXT, c TEXT COLLATE NOCASE, u, b BLOB"


def value(r):
    k = r.randint(0, 12)
    return r.choice(["NULL", str(k), str(k), str(k), f"{k}.0", f"{k}.5", f"'{k}'", f"'{k}.0'", f"'ab{k}'", f"'AB{k}'", f"'aB{k}'", f"x'616230{k:02x}'",
                     str(9007199254740992 + k), str(1 - 2**63 + k), f"'{'long text ' * 40}{k}'", "''", "0.0", "1e300"])


def constant(r):
    v = value(r)
    return r.choice([v] * 8 + [f"CAST({v} AS {r.choice(['TEXT', 'INTEGER', 'REAL', 'BLOB', 'NUMERIC'])})", f"(SELECT {v})", f"coalesce(NULL, {v})"])


def term(r):
    c = r.choice(COLS * 4 + ["id"])
    n = r.random()
    coll = r.choice([""] * 6 + [" COLLATE NOCASE", " COLLATE BINARY", " COLLATE RTRIM"])
    if n < 0.45:
        x, y = c + coll, constant(r)
        if r.random() < 0.2:
            x, y = y, x
        return f"{x} {r.choice(['=', '=', '=', '<', '<=', '>', '>=', '<>', 'IS', 'IS NOT'])} {y}"
    if n < 0.75:
        items = ", ".join(constant(r) for _ in range(r.choice([0, 1, 2, 3, 5, 14])))
        x = c + coll if r.random() < 0.9 else constant(r)
        if r.random() < 0.1:
            items = ", ".join(r.sample(COLS, 2))
        return f"{x} {r.choice(['IN', 'IN', 'IN', 'NOT IN'])} ({items})"
    if n < 0.85:
        return f"{c} {r.choice(['IS NULL', 'IS NOT NULL'])}"
    if n < 0.93:
        return f"{c}{coll} {r.choice(['', '', 'NOT '])}BETWEEN {constant(r)} AND {constant(r)}"
    return r.choice([f"{c} LIKE 'ab%'", f"length({c}) > 3", f"{c}", f"i = u", f"abs(i) = {r.randint(0, 9)}", f"instr({c}, 'b') > 1", f"typeof({c}) = 'text'"])


def cond(r, depth=2):
    n = r.random()
    if depth == 0 or n < 0.3:
        return term(r)
    if n < 0.4:
        return f"NOT ({cond(r, depth - 1)})"
    op = " OR " if n < 0.75 else " AND "
    return op.join(f"({cond(r, depth - 1)})" for _ in range(r.randint(2, 4)))


def page(r):
    """Rows by their rowids, some skipped."""
    at = lambda: r.choice([r.randint(-5, 9100), r.randint(1, 60), 0, 2**63 - 1, -(2**63) + 1])
    terms = [r.choice([f"id {r.choice(['>', '>=', '<', '<='])} {at()}", f"{at()} {r.choice(['>', '>=', '<', '<='])} rowid", f"id BETWEEN {at()} AND {at()}"]) for _ in range(r.choice([1, 1, 2, 3]))]
    if r.random() < 0.1:
        terms.append(term(r))
    return f"SELECT {r.choice(['id', 'id, t', '*'])} FROM t WHERE {' AND '.join(terms)} ORDER BY id{r.choice(['', '', ' DESC'])} LIMIT {r.choice([1, 5, 40, 0])} OFFSET {r.choice([0, 3, 50, 4000, 9500])}"


def query(r):
    if r.random() < 0.15:
        return page(r)
    w = cond(r)
    end = r.choice(["", "", "", f" ORDER BY id LIMIT {r.randint(1, 9)}"])
    what = r.choice(["count(*)", "count(*)", "id", "id", "*", f"id, {r.choice(COLS)}", f"count(*), max({r.choice('irntub')})", f"sum(i), count({r.choice(COLS)})"])
    if "(" in what:
        end = ""
    return f"SELECT {what} FROM t WHERE {w}" + (end or ("" if "(" in what else " ORDER BY id"))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=4)
    p.add_argument("--queries", type=int, default=150)
    p.add_argument("--seed", type=int, default=1)
    a = p.parse_args()
    binary = os.path.abspath(a.bin)
    total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:")
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "w.db")
            rows = [", ".join(value(r) for _ in COLS) for _ in range(r.randint(4500, 9000))]
            setup = [f"CREATE TABLE t ({DECL})"] + [f"INSERT INTO t ({', '.join(COLS)}) VALUES " + ", ".join(f"({x})" for x in rows[i:i + 1500]) for i in range(0, len(rows), 1500)]
            if seed % 2:
                setup += [f"CREATE INDEX i{k} ON t ({c})" for k, c in enumerate(r.sample(COLS, 2) + ["t, i, c"])]
            for s in setup:
                lite.execute(s)
            if subprocess.run([binary, "--json", path], input=";\n".join(setup) + ";", capture_output=True, text=True).returncode:
                sys.exit("could not fill the table")
            for _ in range(a.queries):
                q = query(r)
                total += 1
                run = subprocess.run([binary, "--json", path], input=q + ";", capture_output=True, text=True)
                if run.returncode:
                    sys.exit(f"seed {seed}: {q}\n  exit {run.returncode}\n{run.stderr[-3000:]}")
                got = json.loads(run.stdout)
                try:
                    want = [[{"blob": x.hex()} if isinstance(x, bytes) else x for x in w] for w in lite.execute(q)]
                except sqlite3.Error as e:
                    want = str(e)
                if got["ok"] == isinstance(want, str) or got["ok"] and json.dumps(got["rows"]) != json.dumps(want):
                    x, y = (got["rows"], want) if got["ok"] and not isinstance(want, str) else ([got], [want])
                    at = next((k for k in range(min(len(x), len(y))) if x[k] != y[k]), min(len(x), len(y)))
                    sys.exit(f"seed {seed}: {q}\n  minidb {len(x)} rows, from {at}: {str(x[at:at + 3])[:400]}\n  sqlite {len(y)} rows, from {at}: {str(y[at:at + 3])[:400]}")
    print(f"{total} queries, 0 differ")


if __name__ == "__main__":
    main()
