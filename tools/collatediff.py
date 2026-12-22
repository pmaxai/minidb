#!/usr/bin/env python3
"""Differential test of collations (BINARY, NOCASE, RTRIM) against
Python's sqlite3 (SPEC hard rule 2): a table with collated columns (and
indexes on them, sometimes), random queries with comparisons, IN
(lists, long lists, subqueries), EXISTS, BETWEEN, GROUP BY, DISTINCT, ORDER BY, min/max, count(DISTINCT), joins
and UNIQUE inserts. Prints the differing queries and a summary.

usage: tools/collatediff.py [--bin ./minidb] [--n 2000] [--seed 1]
"""
import argparse
import json
import random
import sqlite3
import subprocess

WORDS = ["apple", "Apple", "APPLE", "apple ", "Apple  ", "b", "B", "B ", "", " ", "zeta", "Zeta", "äpfel", "ÄPFEL",
         "cherry", "Cherry ", "a", "A"]
COLLS = ["BINARY", "NOCASE", "RTRIM"]


def lit(r):
    return "'" + r.choice(WORDS) + "'"


def query(r):
    col = r.choice(["a", "b", "c"])
    c2 = r.choice(["a", "b", "c"])
    ex = r.choice(["", "", f" COLLATE {r.choice(COLLS)}"])
    op = r.choice(["=", "<", ">", "<=", ">=", "!=", "IS"])
    k = r.randint(0, 13)
    ex2 = r.choice(["", "", f" COLLATE {r.choice(COLLS)}"])
    if k == 10:  # (8 values or more: a hash set)
        return f"SELECT id FROM c WHERE {col}{ex} IN ({', '.join(lit(r) for _ in range(r.randint(8, 12)))}) ORDER BY id"
    if k == 11:  # (the subquery's values in a hash set from the second row on)
        return f"SELECT id, {col}{ex} IN (SELECT {c2}{ex2} FROM c WHERE id < {r.randint(9, 20)}) FROM c ORDER BY id"
    if k == 12:
        return f"SELECT id FROM c WHERE {col}{ex} IN (SELECT {c2}{ex2} FROM c WHERE id < {r.randint(2, 20)}) ORDER BY id"
    if k == 13:
        return (f"SELECT id FROM c x WHERE {r.choice(['', 'NOT '])}EXISTS (SELECT 1 FROM c y WHERE y.{c2}{ex2} = x.{col}{ex} "
                f"AND y.id < {r.randint(2, 30)}) ORDER BY id")
    if k == 0:
        return f"SELECT id FROM c WHERE {col}{ex} {op} {lit(r)} ORDER BY id"
    if k == 1:
        return f"SELECT id FROM c WHERE {col}{ex} IN ({lit(r)}, {lit(r)}, {lit(r)}) ORDER BY id"
    if k == 2:
        return f"SELECT id FROM c WHERE {col}{ex} BETWEEN {lit(r)} AND {lit(r)} ORDER BY id"
    if k == 3:
        return f"SELECT {col}{ex} AS v, count(*) FROM c GROUP BY v ORDER BY v{ex}, count(*)"
    if k == 4:
        return f"SELECT count(DISTINCT {col}{ex}), min({col}{ex}), max({col}{ex}) FROM c"
    if k == 5:
        return f"SELECT id, {col} FROM c ORDER BY {col}{ex}, id"
    if k == 6:
        return f"SELECT DISTINCT {col}{ex} FROM c ORDER BY 1{ex}"
    if k == 7:
        return f"SELECT x.id, y.id FROM c x JOIN c y ON x.{col} = y.{c2}{ex} WHERE x.id < 8 ORDER BY 1, 2"
    if k == 8:
        return f"SELECT id FROM c WHERE {lit(r)}{ex} {op} {col} ORDER BY id"
    return f"SELECT {col} FROM c WHERE {col}{ex} {op} {lit(r)} ORDER BY {col}{ex} DESC, id LIMIT 5"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    r = random.Random(a.seed)
    setup = ["CREATE TABLE c (id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE, b TEXT COLLATE RTRIM, c TEXT)"]
    rows = ", ".join(f"({i}, {lit(r)}, {lit(r)}, {lit(r)})" for i in range(1, 41))
    setup.append(f"INSERT INTO c VALUES {rows}")
    if a.seed % 2:
        setup.append("CREATE INDEX c_a ON c (a)")
        setup.append("CREATE INDEX c_c ON c (c COLLATE NOCASE)")
    setup.append("CREATE TABLE u (k TEXT COLLATE NOCASE UNIQUE, v INTEGER)")
    setup.append("CREATE TABLE u2 (k TEXT, v INTEGER, UNIQUE (k COLLATE RTRIM))")
    setup.append("CREATE UNIQUE INDEX u2_v ON u2 (v, k COLLATE NOCASE)")
    qs = [query(r) for _ in range(a.n)]
    ins = [f"INSERT INTO u VALUES ({lit(r)}, {i})" for i in range(20)]
    ins += [f"INSERT INTO u2 VALUES ({lit(r)}, {i % 3})" for i in range(30)]
    ins += [f"INSERT INTO u2 VALUES ({lit(r)}, {i % 3}) ON CONFLICT (k) DO UPDATE SET v = v + 10" for i in range(10)]
    stmts = setup + qs + ins + ["SELECT k, v FROM u ORDER BY v", "SELECT k, v FROM u2 ORDER BY v, k"]
    out = subprocess.run([a.bin, "--json"], input="".join(s + ";\n" for s in stmts).encode(),
                         capture_output=True).stdout.decode().splitlines()
    con = sqlite3.connect(":memory:")
    # (sqlite3 answers `x IN (SELECT y COLLATE …)` through a BINARY or
    # NOCASE index on x by the index's collation, even with duplicate rows;
    # those are compared with a database without the indexes)
    plain = sqlite3.connect(":memory:")
    differ = 0
    for st, line in zip(stmts, out):
        ref = plain if "IN (SELECT" in st else con
        if ref is con and not st.startswith("CREATE INDEX"):
            try:
                plain.execute(st)
            except Exception:
                pass
        try:
            want = [list(x) for x in ref.execute(st).fetchall()]
        except Exception:
            want = "ERROR"
        got = json.loads(line)
        g = got.get("rows", []) if got.get("ok") else "ERROR"
        if st.startswith(("CREATE", "INSERT")):
            if (want == "ERROR") != (g == "ERROR"):
                differ += 1
                print(f"DIFF {st}: sqlite {want}, minidb {g}")
            continue
        if g != want:
            differ += 1
            print(f"DIFF {st}: sqlite {str(want)[:200]}, minidb {str(g)[:200]}")
    print(f"{len(stmts)} statements, {differ} differ")


if __name__ == "__main__":
    main()
