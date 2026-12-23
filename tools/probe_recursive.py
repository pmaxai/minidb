#!/usr/bin/env python3
"""Random WITH RECURSIVE queries against Python's sqlite3 (SPEC hard rule
2; stage 4): initial selects of one or two cores (VALUES, constants, a
table), UNION or UNION ALL, one or two recursive cores (arithmetic,
joins with a tree table, NULLs), walks over a tree and a graph (joins of
every kind and order, further tables, subqueries, with and without indexes:
cte.c batch_step), the recursive select's ORDER BY (column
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

    setup.append("CREATE TABLE edge (a INTEGER, b INTEGER, w INTEGER);")
    setup.append("INSERT INTO edge VALUES " + ", ".join(f"({r.randint(1, 30)}, {r.randint(1, 30)}, {r.randint(0, 9)})" for _ in range(r.choice([20, 60, 90]))) + ";")
    setup.append(r.choice(["CREATE INDEX edge_a ON edge (a);", "CREATE INDEX edge_ab ON edge (a, b);", "SELECT 1;"]))
    setup.append(r.choice(["CREATE INDEX tree_p ON tree (parent);", "SELECT 1;"]))

    def walk():
        """A walk over the graph; its rows are compared in order."""
        start = r.choice([f"SELECT {r.randint(1, 9)} AS id, 0 AS d", f"SELECT id, 0 AS d FROM tree WHERE parent = {r.randint(1, 4)}",
                          "VALUES(1, 0), (2, 0), (3, 1)", f"SELECT a, 0 FROM edge WHERE w = {r.randint(0, 9)}"])
        k = r.randint(1, 3)
        col = "e.b"
        frm = r.choice([
            "c JOIN edge e ON e.a = c.id", "edge e JOIN c ON e.a = c.id", "c, edge e", "edge e, c", "c CROSS JOIN edge e ON e.a = c.id",
            "edge e CROSS JOIN c ON e.a = c.id", "c LEFT JOIN edge e ON e.a = c.id", "edge e LEFT JOIN c ON e.a = c.id AND c.d < 2",
            "c JOIN edge e ON e.a = c.id JOIN tree t ON t.id = e.b", "tree t JOIN edge e ON t.id = e.b JOIN c ON e.a = c.id",
            "c JOIN edge e ON e.a = c.id LEFT JOIN tree t ON t.parent = e.b AND t.w > 4", "c JOIN edge e ON e.a BETWEEN c.id AND c.id + 1",
            "c JOIN (SELECT a, max(b) AS b, 1 AS w FROM edge GROUP BY a) e ON e.a = c.id", "c JOIN (SELECT a, b, w FROM edge WHERE w > 2) e ON e.a = c.id",
            "edge e JOIN c ON e.a + 0 = c.id", "c JOIN edge e ON e.w = c.d", "c JOIN tree e2 ON e2.parent = c.id JOIN edge e ON e.a = e2.id",
            "c RIGHT JOIN edge e ON e.a = c.id AND c.d < 1"])  # (compared without order: SQLite makes it another join)
        cond = [f"c.d < {k}"]
        if "ON" not in frm:
            cond.append("e.a = c.id")
        cond += r.sample(["e.w <> 3", "e.b % 7 > 0", "NOT EXISTS (SELECT 1 FROM tree x WHERE x.id = e.b AND x.w = c.d)", "e.b NOT IN (SELECT id FROM tree WHERE w = 5)",
                          "c.id < e.b"], r.choice([0, 0, 1, 2]))
        d = r.choice(["c.d + 1", "c.d + 1", "c.d + 1", "c.d + 1 + (SELECT count(*) FROM tree x WHERE x.parent = e.b) / 9"])
        op = r.choice(["UNION ALL", "UNION ALL", "UNION"])
        tail = r.choice(["", "", "", " LIMIT 40", " LIMIT 25 OFFSET 7", " ORDER BY 2 DESC", " ORDER BY 1 LIMIT 30"])
        cte = f"WITH RECURSIVE c(id, d) AS ({start} {op} SELECT {col}, {d} FROM {frm} WHERE {' AND '.join(cond)}{tail}) "
        return cte + r.choice(["SELECT * FROM c;", "SELECT * FROM c;", f"SELECT * FROM c LIMIT {r.randint(1, 60)};", "SELECT count(*), sum(id), max(d) FROM c;",
                               "SELECT d, count(*) FROM c GROUP BY d ORDER BY d;", "SELECT DISTINCT id FROM c ORDER BY id;"] if "RIGHT" not in frm else ["SELECT * FROM c ORDER BY d, id;"] if "LIMIT" not in tail else
                              ["SELECT count(*) FROM c;"]), True

    def query():
        if r.random() < 0.4:
            return walk()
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
