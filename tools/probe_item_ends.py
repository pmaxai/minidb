#!/usr/bin/env python3
"""The first rows, groups and values by an index on an expression, a partial
one or one with a collation: ORDER BY … LIMIT, GROUP BY … LIMIT, DISTINCT,
min() and max(), with conditions and OFFSET, while rows come, change and go;
against sqlite3 (cold_index.c, lead.c, scanorder.c `scan_first_keys`). Best
also through tools/cold_shell.py, where each query finds the table in the file.

  tools/probe_item_ends.py [--bin ./minidb] [--rounds N] [--queries N] [--seed N] [--rows N] [--show N] [--writes]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ITEMS = ["lower(s)", "length(s)", "a + b", "a % 7", "abs(b - 20)", "s", "e", "json_extract(j, '$.k')", "coalesce(r, a)", "r * 2", "e || a", "b", "a"]


def value(r, n):
    a, b = r.choice(["NULL"] + [r.randrange(60)] * 12), r.choice(["NULL"] + [r.randrange(n)] * 12)
    s = r.choice(["NULL"] + [f"'{r.choice(['Ab', 'aB', 'Name', 'https://example.org/', 'x'])}{r.randrange(n // 2 + 1)}'"] * 12)
    e = f"'{r.choice(['Mail', 'mail', 'MAIL', 'z'])}{r.randrange(n // 3 + 1)}'"
    return f"{a}, {b}, {s}, {e}, {r.choice(['NULL', r.randrange(9), r.randrange(90) / 4])}, '{{\"k\": {r.choice(['null', r.randrange(40), chr(34) + 't' + str(r.randrange(9)) + chr(34)])}}}'"


def query(r, n):
    x, y = r.choice(ITEMS), r.choice(ITEMS)
    term = lambda: r.choice([f"a > {r.randrange(60)}", f"b < {r.randrange(n)}", f"s LIKE 'n%'", f"{x} IS NOT NULL", f"b % 3 = {r.randrange(3)}", f"a = {r.randrange(60)}", f"id > {r.randrange(n)}", f"{y} > {r.choice(['5', chr(39) + 'm' + chr(39)])}", "a > 20"])
    where = " AND ".join(term() for _ in range(r.choice([0, 0, 1, 1, 2])))
    where = f" WHERE {where}" if where else ""
    d, k = r.choice(["", " DESC"]), r.random()
    limit = f" LIMIT {r.choice([1, 1, 3, 10, 40])}" + r.choice(["", "", f" OFFSET {r.randrange(60)}"])
    if k < 0.3:
        return f"SELECT id, quote({x}) FROM t{where} ORDER BY {x}{d}, id{r.choice(['', d, d])}{limit}"
    if k < 0.45:
        return f"SELECT upper(quote({r.choice(['min', 'max'])}({x}))){r.choice(['', '', ', count(*)', f', max({y})'])} FROM t{where}"
    if k < 0.75:
        what = r.choice(["count(*)", "sum(b)", "count(*), max(id)", "min(s)", "count(DISTINCT b)"])
        having = r.choice(["", "", "", " HAVING count(*) > 1", " HAVING max(a) > 30"])
        return f"SELECT upper(quote({x})), {what} FROM t{where} GROUP BY {x}{having}{r.choice(['', f' ORDER BY {x}{d}'])}{limit}"
    if k < 0.9:
        return f"SELECT DISTINCT {x} AS v FROM t{where} ORDER BY v{d}{limit}"
    return f"SELECT {x} IS NULL, count(*) FROM t{where} GROUP BY 1 ORDER BY 1"


def change(r, n):
    k = r.random()
    if k < 0.4:
        return f"INSERT INTO t(a, b, s, e, r, j) VALUES {', '.join('(' + value(r, n) + ')' for _ in range(r.choice([1, 3, 20])))}"
    if k < 0.8:
        return f"UPDATE t SET {r.choice(['a = a + 1', 'b = 0', 's = NULL', 's = upper(s)', 'r = -1', 'a = -5', 'b = 999999'])} WHERE id {r.choice(['=', '%  7 =', '% 50 ='])} {r.randrange(7)}"
    return f"DELETE FROM t WHERE id % {r.choice([11, 40, n])} = {r.randrange(9)}"


def plain(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return x.upper() if isinstance(x, str) else x


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=60)
    p.add_argument("--queries", type=int, default=25)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--rows", type=int, default=0)
    p.add_argument("--show", type=int, default=5)
    p.add_argument("--writes", action="store_true", help="through tools/cold_shell.py: changes have processes of their own, too")
    a = p.parse_args()
    if a.writes:
        os.environ["MINIDB_COLD_WRITES"] = "1"
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = a.rows or r.choice([30, 300, 3000, 9000])
        load = ["CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT, s TEXT, e TEXT COLLATE NOCASE, r REAL, j TEXT)"]
        load += [f"INSERT INTO t(a, b, s, e, r, j) VALUES {', '.join('(' + value(r, n) + ')' for _ in range(min(500, n - i)))}" for i in range(0, n, 500)]
        for i in range(r.choice([1, 2, 3])):
            items = r.sample(ITEMS, r.choice([1, 1, 2]))
            load.append(f"CREATE INDEX i{i} ON t({', '.join(x + r.choice(['', '', '', ' DESC', ' COLLATE NOCASE']) for x in items)}){r.choice(['', '', '', ' WHERE a > 20', ' WHERE s IS NOT NULL'])}")
        steps = []
        for _ in range(a.queries):
            steps.append(query(r, n))
            if r.random() < 0.2:
                steps.append(change(r, n))
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load:
            db.execute(s)
        want = [[list(x) for x in db.execute(q)] for q in steps]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + steps) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        got = [json.loads(x) for x in out] + [{}] * (len(steps) - len(out))
        for q, g, w in zip(steps, got, want):
            total += 1
            have = g.get("rows", [])
            have, w = ([[plain(x) for x in row] for row in rows] for rows in (have, w))  # (which of equal values is not told)
            if not g.get("ok") or have != w:
                differ += 1
                if differ <= a.show:
                    print(f"seed {seed} ({n} rows): {'; '.join(s for s in load if 'INDEX' in s)}\n  {q}\n  minidb  {str(g.get('rows', g))[:200]}\n  sqlite3 {str(w)[:200]}")
    print(f"{total} statements, {differ} differ")


if __name__ == "__main__":
    main()
