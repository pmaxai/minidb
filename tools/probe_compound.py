#!/usr/bin/env python3
"""Random compound SELECTs (UNION [ALL] / INTERSECT / EXCEPT, with and
without ORDER BY / LIMIT, as scalar subqueries) compared with SQLite row
by row, in order. With --ties small tables of values that are equal but not
the same (1 and 1.0, 'a' and 'A' of a NOCASE column) and of rows equal in
the ORDER BY, with indexes: which of them stands for the others and comes
first is up to the plan of each core (compound.c, order_cores). With --coll the columns have
NOCASE / RTRIM collations and the cores add COLLATE, upper() and
literals (and views that are a UNION ALL are read, too): a compound's columns take the leftmost core's collation that
has one (dedup, the order of its rows, ORDER BY n).

usage: tools/probe_compound.py [--bin ./minidb] [--seed 1] [--n 400] [--coll | --ties]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys


def ties(args):
    sys.argv = sys.argv[:1]  # (the other probe reads it)
    from probe_end_rows import table
    r, bad, n = random.Random(args.seed), 0, 0
    while n < args.n:
        load = table(r, "t") + table(r, "u")
        con = sqlite3.connect(":memory:")
        for s in load: con.execute(s)
        queries = []
        for _ in range(30):
            cols = r.choice(["d", "b", "k", "d, b", "d, b", "b, d", "d, id"])
            by = lambda: r.choice(["d", "b", "k"])
            where = lambda t="": r.choice(["", "", " WHERE %sk > 3" % t, " WHERE %sd > 1" % t, " WHERE %sid < 12" % t, " WHERE %sb = 2" % t])
            def core():
                x = r.random()
                if x < 0.75: return "SELECT %s FROM %s%s" % (cols, r.choice("tu"), where())
                if x < 0.85: return "SELECT DISTINCT %s FROM %s%s" % (cols, r.choice("tu"), where())
                one = cols.split(", ")
                if x < 0.93: return "SELECT %s FROM %s%s" % (", ".join("t." + c if i == 0 else "u." + c for i, c in enumerate(one)), r.choice(["t JOIN u ON u.k = t.k", "t JOIN u ON u.id = t.k", "t LEFT JOIN u ON u.k = t.id"]), where("t."))
                return "SELECT %s FROM %s%s GROUP BY %s" % (", ".join([one[0]] + ["max(%s)" % c for c in one[1:]]), r.choice("tu"), where(), one[0])
            m = r.choice([2, 2, 2, 3, 4])
            q = core()
            for _ in range(m - 1): q += r.choice([" UNION ALL ", " UNION ALL ", " UNION ", " EXCEPT ", " INTERSECT "]) + core()
            desc = lambda: r.choice(["", " DESC", " COLLATE NOCASE"])
            q += r.choice(["", " ORDER BY 1" + desc(), " ORDER BY 1" + desc()] + ([" ORDER BY 2" + desc(), " ORDER BY 2%s, 1%s" % (desc(), desc())] if ", " in cols else []))
            q += r.choice(["", "", " LIMIT 3", " LIMIT 4 OFFSET 1"])
            if ", " not in cols and r.random() < 0.15: q = "SELECT id, (%s LIMIT 1%s) FROM t x" % (q.split(" LIMIT")[0].replace("k > 3", "k > x.k").replace("id < 12", "id < x.id"), r.choice(["", " OFFSET 1"]))
            queries.append(q)
        out = subprocess.run([args.bin, "--json"], input=";\n".join(load + queries) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for q, line in zip(queries, out):
            n += 1
            exp = [list(x) for x in con.execute(q)]
            got = json.loads(line).get("rows")
            if repr(got) == repr(exp): continue
            if q.startswith("SELECT id, (") and got and all(x == y or str(x[1]).lower() == str(y[1]).lower() for x, y in zip(got, exp)): continue  # (from the second run on in the order that is at hand)
            if q.startswith("SELECT id, (SELECT DISTINCT") and "OFFSET 1" in q and got and all(x == y or x[1] is None for x, y in zip(got, exp)): continue  # (SELECT DISTINCT b … WHERE b = 2 … LIMIT 1 OFFSET 1 gives the 2 there though it is the only row: a mistake of sqlite3's)
            bad += 1
            if bad <= 5: print("\n".join(s + ";" for s in load if "INSERT" not in s) + "\n%s;\n   got: %s\nsqlite: %s\n" % (q, str(got)[:300], str(exp)[:300]))
        con.close()
    print("%d compounds of equal rows, %d differ" % (n, bad))
    sys.exit(bad > 0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=400)
    ap.add_argument("--coll", action="store_true")
    ap.add_argument("--ties", action="store_true")
    args = ap.parse_args()
    if args.ties: return ties(args)
    rng = random.Random(args.seed)
    setup = ["CREATE TABLE a(x, y);", "CREATE TABLE b(x, y);"]
    vals = ["NULL", "1", "2", "3", "-4", "2.5", "'b'", "'a'", "'B'", "x'01'"]
    colsets = ["x, y", "y, x", "x, x", "y, 1"]
    if not args.coll and rng.random() < 0.5: # (equal values are the same, then)
        setup, vals = ["CREATE TABLE a(x INT, y INT);", "CREATE TABLE b(x INT, y INT);"], ["NULL", "1", "2", "3", "4", "5", "6"]
    if args.coll:
        setup = ["CREATE TABLE a(x TEXT COLLATE NOCASE, y);", "CREATE TABLE b(x, y TEXT COLLATE RTRIM);"]
        vals = ["NULL", "1", "2", "'b'", "'a'", "'B'", "'A'", "'a '", "'b  '", "'B '"]
        colsets += ["x COLLATE NOCASE, y", "upper(x), y", "'A', x", "y COLLATE RTRIM, x", "x COLLATE BINARY, y"]
    for t in "ab":
        for _ in range(12):
            setup.append(f"INSERT INTO {t} VALUES ({rng.choice(vals)}, {rng.choice(vals)});")
    setup += ["CREATE VIEW v AS SELECT * FROM a UNION ALL SELECT * FROM b;", "CREATE VIEW w AS SELECT * FROM a WHERE x IS NOT 2 UNION ALL SELECT * FROM a;"]
    ops = ["UNION", "UNION ALL", "INTERSECT", "EXCEPT"]
    queries = []
    for _ in range(args.n):
        k = rng.randint(2, 4)
        tails = ["", "", " ORDER BY 2", " ORDER BY 1 DESC", " LIMIT 3", " ORDER BY 2 LIMIT 4 OFFSET 1"]
        if args.coll:
            tails += [" ORDER BY 1, 2", " ORDER BY 2 DESC, 1", " ORDER BY 1 COLLATE NOCASE", " ORDER BY 2 COLLATE BINARY, 1 LIMIT 5"]
        tail = rng.choice(tails)
        cores = []
        for c in range(k):
            t = rng.choice("ababwv")
            cols = rng.choice(colsets)
            w = rng.choice(["", f" WHERE x IS NOT {rng.choice(vals)}", " WHERE y > 1", ""])
            cores.append(f"SELECT {cols} FROM {t}{w}")
        q = cores[0]
        for c in cores[1:]:
            q += f" {rng.choice(ops)} {c}"
        if rng.random() < 0.2:
            queries.append(f"SELECT ({q.replace(', ', ' + 0 * length(', 1).replace(' FROM', ') FROM', 1)}{tail});")
        else:
            queries.append(q + tail + ";")
    con = sqlite3.connect(":memory:")
    for s in setup:
        con.execute(s)
    out = subprocess.run([args.bin, "--json"], input="\n".join(setup + queries) + "\n", capture_output=True,
                         text=True).stdout.splitlines()[len(setup):]
    bad = errs = order = 0
    for q, line in zip(queries, out):
        got = json.loads(line)
        try:
            exp = [[(v.hex().upper() if isinstance(v, bytes) else v) for v in r] for r in con.execute(q).fetchall()]
        except sqlite3.Error:
            errs += 1
            continue
        rows = got.get("rows")
        if rows is not None:
            rows = [[(v["blob"] if isinstance(v, dict) and "blob" in v else v) for v in r] for r in rows]
        if rows != exp and rows is not None and (" EXCEPT " in q or " INTERSECT " in q) and " LIMIT " not in q and "ORDER BY" not in q:
            order += sorted(rows, key=str) == sorted(exp, key=str)  # (3.55 merges UNION ALL after them in key order)
            if sorted(rows, key=str) == sorted(exp, key=str):
                continue
        if rows != exp:
            bad += 1
            if bad <= 5:
                print("DIFF", q, "\n  minidb", str(got)[:240], "\n  sqlite", str(exp)[:240])
    bad += abs(len(out) - len(queries))
    print(f"{len(queries)} queries ({errs} errors in sqlite3, {order} in another order), {bad} differ")
    sys.exit(1 if bad or len(out) != len(queries) else 0)


if __name__ == "__main__":
    main()
