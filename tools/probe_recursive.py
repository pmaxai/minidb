#!/usr/bin/env python3
"""Random WITH RECURSIVE queries against Python's sqlite3 (SPEC hard rule
2; stage 4): initial selects of one or two cores (VALUES, constants, a
table), UNION or UNION ALL, one or two recursive cores (arithmetic,
joins with a tree table, NULLs), the recursive select's ORDER BY (column
numbers, names of the initial select's result, DESC, NULLS FIRST/LAST),
LIMIT and OFFSET, and outer queries that read the CTE (plain, WHERE,
LIMIT/OFFSET that ends a recursion that would not end by itself,
aggregates, ORDER BY, joins, subqueries). Rows are compared in order
when the outer query has ORDER BY or LIMIT (a CTE is read in the order
its rows were made), else as sorted lists. Exit 1 on a difference.

usage: tools/probe_recursive.py [--bin ./minidb] [--seed 1] [--queries 300]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--queries", type=int, default=300)
    a = ap.parse_args()
    r = random.Random(a.seed)
    setup = ["CREATE TABLE tree (id INTEGER PRIMARY KEY, parent INTEGER, name TEXT, w INTEGER);"]
    rows = []
    for i in range(1, 41):
        parent = None if i == 1 else r.randint(1, i - 1)
        rows.append(f"({i}, {'NULL' if parent is None else parent}, 'n{i}', {r.choice(['NULL', str(r.randint(0, 9))])})")
    setup.append("INSERT INTO tree VALUES " + ", ".join(rows) + ";")

    def query():
        op = r.choice(["UNION ALL", "UNION ALL", "UNION"])
        kind = r.choice(["count", "count", "tree", "pair"])
        inner_tail = ""
        if r.random() < 0.4:
            terms = []
            for _ in range(r.randint(1, 2)):
                t = r.choice(["1", "2", "x", "y"] if kind != "tree" else ["1", "2", "id", "d"])
                if kind == "count" and t in ("y", "2"):
                    t = "1"
                if kind == "count" and t == "x":
                    t = "x" if r.random() < 0.5 else "1"
                terms.append(t + r.choice(["", " DESC", " ASC", " NULLS FIRST", " DESC NULLS LAST"]))
            inner_tail += " ORDER BY " + ", ".join(terms)
        bounded = True
        if r.random() < 0.5:
            inner_tail += f" LIMIT {r.randint(0, 30)}"
            if r.random() < 0.4:
                inner_tail += f" OFFSET {r.randint(0, 5)}"
        if kind == "count":
            stop = "" if r.random() < 0.3 else f" WHERE x < {r.randint(1, 40)}"
            bounded = bool(stop) or "LIMIT" in inner_tail
            anchor = r.choice(["SELECT 1 AS x", "VALUES(1)", "SELECT 3 AS x", "VALUES(1) UNION ALL VALUES(2)"])
            if anchor.startswith("VALUES(1) UNION"):
                anchor_names = ["column1"]
            else:
                anchor_names = ["x"] if "AS x" in anchor else ["column1"]
            steps = [f"SELECT x + {r.choice([1, 2, 3])} FROM c{stop}"]
            if r.random() < 0.3:
                steps.append(f"SELECT x * 2 FROM c WHERE x < {r.randint(1, 30)}")
            cols = "c(x)"
            body = anchor + f" {op} " + f" {op} ".join(steps)
            inner_tail = inner_tail.replace(" y", " x")
            if anchor_names == ["column1"]:
                inner_tail = inner_tail.replace("ORDER BY x", "ORDER BY 1").replace(", x", ", 1")
        elif kind == "pair":
            stop = f" WHERE x < {r.randint(2, 12)}"
            cols = "c(x, y)"
            body = (f"SELECT 1 AS x, {r.choice(['1', 'NULL', '0'])} AS y {op} "
                    f"SELECT x + 1, {r.choice(['y * 2', 'y + x', 'NULL', 'x % 3'])} FROM c{stop}")
        else:
            cols = "c(id, d)"
            start = r.randint(1, 5)
            body = (f"SELECT {start} AS id, 0 AS d {op} "
                    f"SELECT tree.id, c.d + 1 FROM tree JOIN c ON tree.parent = c.id"
                    + (f" WHERE c.d < {r.randint(1, 4)}" if r.random() < 0.5 else ""))
            inner_tail = inner_tail.replace(" x", " id").replace(" y", " d")
        cte = f"WITH RECURSIVE {cols} AS ({body}{inner_tail}) "
        first = cols[2:-1].split(", ")[0]
        outer_kind = r.choice(["plain", "where", "agg", "order", "join", "sub"] if bounded else ["plain", "where"])
        if not bounded:
            lim = f" LIMIT {r.randint(1, 12)}" + (f" OFFSET {r.randint(1, 4)}" if r.random() < 0.3 else "")
            if outer_kind == "plain":
                return cte + f"SELECT * FROM c{lim};", True
            return cte + f"SELECT {first} FROM c WHERE {first} > {r.randint(2, 9)}{lim};", True
        if outer_kind == "plain":
            lim = f" LIMIT {r.randint(1, 8)}" if r.random() < 0.3 else ""
            return cte + f"SELECT * FROM c{lim};", bool(lim)
        if outer_kind == "where":
            return cte + f"SELECT {first} FROM c WHERE {first} > {r.randint(0, 6)};", False
        if outer_kind == "agg":
            return cte + f"SELECT count(*), sum({first}), min({first}), max({first}) FROM c;", False
        if outer_kind == "order":
            return cte + f"SELECT * FROM c ORDER BY {first} DESC LIMIT {r.randint(1, 10)};", True
        if outer_kind == "join":
            return cte + f"SELECT c.{first}, tree.name FROM c JOIN tree ON tree.id = c.{first};", False
        return cte + f"SELECT count(*) FROM tree WHERE id IN (SELECT {first} FROM c);", False

    qs = [query() for _ in range(a.queries)]
    db = sqlite3.connect(":memory:")
    for s in setup:
        db.execute(s)
    inp = "\n".join(setup + [q for q, _ in qs]) + "\n"
    out = subprocess.run([a.bin, "--json"], input=inp, capture_output=True, text=True, timeout=600).stdout.splitlines()
    out = out[len(setup):]
    bad = 0
    for (q, ordered), o in zip(qs, out):
        try:
            want = [list(x) for x in db.execute(q.rstrip(";"))]
        except sqlite3.Error as e:
            want = "error"
        g = json.loads(o)
        got = g["rows"] if g.get("ok") else "error"
        if want != "error" and got != "error" and not ordered:
            want, got = sorted(want, key=repr), sorted(got, key=repr)
        if want != got:
            bad += 1
            if bad <= 8:
                print("DIFF", q)
                print("   sqlite", want if want == "error" else want[:12])
                print("   minidb", got if got == "error" else got[:12], "" if g.get("ok") else g["error"]["message"])
    print(f"{len(qs)} queries, {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
