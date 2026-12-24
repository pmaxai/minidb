#!/usr/bin/env python3
"""filter_scan methods must give the same answers: a random script over
tables big enough for the column copies (>= 2048 rows; mixed INTEGER,
REAL, NULL and TEXT values in numeric columns, a TEXT column, a column
without affinity), WHERE chains of numeric terms and of trees (OR, NOT, IN,
BETWEEN, IS, coalesce(), %) mixed with other terms,
ORDER BY / LIMIT / DESC, aggregates, UPDATE / DELETE / INSERT between
queries, a rollback, and hybrid-like LEFT JOINs with
`a.k IS NOT NULL OR b.k IS NOT NULL` (the semi-join list; e holds
ascending integers until an INSERT puts a NULL) runs with
MINIDB_FILTER_SCAN=rows and with =columns; every output line must be
equal (exit 1 if not). With --sqlite, SELECT results are also compared
with sqlite3 as sorted row sets.
Usage: tools/probe_filter_scan.py [--bin ./minidb] [--seed S] [--rows N]
       [--queries Q] [--sqlite]"""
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
ap.add_argument("--rows", type=int, default=5000)
ap.add_argument("--queries", type=int, default=300)
ap.add_argument("--sqlite", action="store_true")
args = ap.parse_args()
rng = random.Random(args.seed)


def num():
    x = rng.random()
    if x < 0.08:
        return "NULL"
    if x < 0.12:
        return rng.choice(["'x'", "'12'", "'3.5'", "''", "x'01'"])
    if x < 0.3:
        return f"{rng.randint(-20, 20) + rng.choice([0.5, 0.25, 0.0])}"
    return str(rng.randint(-20, 20))


def term():
    col = rng.choice(["a", "b", "d", "id", "a", "b"])
    op = rng.choice(["<", "<=", ">", ">=", "=", "<>", "!="])
    k = rng.choice([str(rng.randint(-15, 15)), f"{rng.randint(-15, 15)}.5", "3.0", "-0.0", "9223372036854775807"])
    return f"{k} {op} {col}" if rng.random() < 0.2 else f"{col} {op} {k}"


def other():
    return rng.choice(["c LIKE '%1%'", "a IS NULL", "b IS NOT NULL", "abs(a) > 3", "c > 'm'", "typeof(d) = 'text'",
                       "a + b > 2", "d = 'x'", "c IS NULL", "a IN (1, 2, 3)"])


TEXTS = ["'x'", "'12'", "'3.5'", "''", "'7'", "'55'", "'a longer text'", "'a longer one'", "'a longer'", "'a longe'"]


def items(col):
    n = rng.choice([1, 2, 3, 5, 20])
    if col == "c":
        x = [rng.choice(TEXTS + [str(rng.randint(0, 99)), "'%d'" % rng.randint(0, 99)]) for _ in range(n)]
    else:
        x = [rng.choice([str(rng.randint(-20, 20)), str(rng.randint(-20, 20)), f"{rng.randint(-20, 20)}.5", "4.0", rng.choice(TEXTS)]) for _ in range(n)]
    if rng.random() < 0.15:
        x.append("NULL")
    return ", ".join(x)


def simple():
    k = rng.random()
    col = rng.choice(["a", "b", "c", "d", "id", "e", "a"])
    if k < 0.3:
        return term()
    if k < 0.5:
        return f"{col} {rng.choice(['', '', 'NOT '])}IN ({items(col)})"
    if k < 0.58:
        return f"{rng.choice(['a', 'b', 'd'])} {rng.choice(['', 'NOT '])}IN (SELECT {rng.choice(['k', 'k', 'v', 'nullif(k, 3)'])} FROM {rng.choice(['s1', 's2'])}{rng.choice(['', ' WHERE k > 100', ' WHERE k < 9'])})"
    if k < 0.7:
        lo, hi = rng.randint(-20, 20), rng.randint(-20, 20)
        return f"{col} {rng.choice(['', 'NOT '])}BETWEEN " + (f"{lo} AND {hi}" if col != "c" else f"'{lo}' AND '{hi}'")
    if k < 0.76:
        return f"{col} IS {rng.choice(['', 'NOT '])}NULL"
    if k < 0.86:
        return f"{rng.choice(['id', 'a', 'e', 'd', 'b'])} % {rng.choice([2, 3, 7, 10, 1, 1000003, 3000000000])} {rng.choice(['=', '<>', '<', '>='])} {rng.choice([0, 1, 3, -1, 0.5])}"
    if k < 0.89:
        return f"{rng.choice(['a', 'b', 'd', 'e'])}"
    if k < 0.93:
        f = rng.choice(["coalesce", "ifnull"])
        if col == "c":
            return f"{f}(c, {rng.choice(TEXTS)}) {rng.choice(['=', '<>', '<', '>='])} {rng.choice(TEXTS + ['7'])}"
        return f"{f}({col}, {rng.choice(['0', '5', '1.5', chr(39) + '5' + chr(39)])}) {rng.choice(['=', '<>', '<', '>='])} {rng.choice(['0', '5', '-3', '2.5', chr(39) + '5' + chr(39)])}"
    if k < 0.96:
        return f"{col} IS {rng.choice(['', 'NOT '])}{rng.choice(TEXTS if col == 'c' else ['0', '5', '-3', '2.5', chr(39) + '5' + chr(39)])}"
    return f"c {rng.choice(['=', '<>', '<', '>='])} {rng.choice(TEXTS + ['5'])}"


def tree(depth):
    if depth == 0 or rng.random() < 0.3:
        return simple()
    k = rng.random()
    if k < 0.2:
        return f"NOT ({tree(depth - 1)})"
    return f"({tree(depth - 1)} {'OR' if k < 0.65 else 'AND'} {tree(depth - 1)})"


def where():
    if rng.random() < 0.5:
        return " AND ".join(rng.choice([term, other, lambda: tree(1), lambda: tree(2), lambda: tree(3)])() for _ in range(rng.choice([1, 1, 2, 3])))
    parts = [term() for _ in range(rng.randint(1, 3))]
    if rng.random() < 0.5:
        parts.append(other())
    if rng.random() < 0.2:
        parts.insert(0, other())
    w = " AND ".join(parts)
    if rng.random() < 0.1:
        w = f"({w}) OR {term()}"
    return w


stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b REAL, c TEXT, d, e INTEGER);",
         "CREATE TABLE s1 (k INTEGER, v TEXT);", "CREATE TABLE s2 (k REAL, v TEXT);"]
rows = []
LONG = rng.random() < 0.5  # (texts longer than what the copies hold of them)
for i in range(args.rows):
    rows.append(f"({i + 1}, {num()}, {num()}, {rng.choice(['NULL', repr(str(rng.randint(0, 99))), repr(str(rng.randint(0, 99))), rng.choice(TEXTS) if LONG else "'8'"])}, {num()}, {(i + 1) // 2})")
    if len(rows) == 500:
        stmts.append("INSERT INTO t VALUES " + ",".join(rows) + ";")
        rows = []
if rows:
    stmts.append("INSERT INTO t VALUES " + ",".join(rows) + ";")
stmts.append("INSERT INTO s1 VALUES " + ",".join(f"({rng.randint(-20, 20)}, 'v{i}')" for i in range(12)) + ";")
stmts.append("INSERT INTO s2 VALUES " + ",".join(f"({rng.randint(-20, 20) + rng.choice([0, 0.5])}, 'w{i}')" for i in range(8)) + ";")
selects = []
for _ in range(args.queries):
    x = rng.random()
    if x < 0.35:
        q = f"SELECT id, a, b, c, d FROM t WHERE {where()};"
    elif x < 0.45:
        q = f"SELECT id FROM t WHERE {where()} ORDER BY {rng.choice(['b', 'a DESC', 'id DESC', 'c'])}, id LIMIT {rng.randint(1, 20)};"
    elif x < 0.55:
        q = f"SELECT count(*), sum(a), max(b) FROM t WHERE {where()};"
    elif x < 0.62:
        q = f"SELECT a, count(*) FROM t WHERE {where()} GROUP BY a;"
    elif x < 0.72:
        j = rng.choice(["a", "b", "d", "e", "id"])  # (e: ascending integers, found by binary search while they are)
        q = (f"SELECT t.id, s1.v, s2.v FROM t LEFT JOIN s1 ON s1.k = t.{j} LEFT JOIN s2 ON s2.k = t.{j} "
             f"WHERE s1.k IS NOT NULL OR s2.k IS NOT NULL;")
    elif x < 0.78:
        stmts.append(f"UPDATE t SET a = {num()}, d = {num()} WHERE {where()};")
        q = f"SELECT id, a, d FROM t WHERE {where()};"
    elif x < 0.82:  # (the column copies close the gaps of a few deleted rows: colcache.c cc_close_gaps)
        lo = rng.randint(1, args.rows)
        stmts.append(rng.choice([f"DELETE FROM t WHERE {term()} AND id % {rng.randint(5, 40)} = 0;",
                                 f"DELETE FROM t WHERE id = {lo};",
                                 f"DELETE FROM t WHERE id BETWEEN {lo} AND {lo + rng.randint(0, 30)};"]))
        q = f"SELECT count(*) FROM t WHERE {where()};"
    elif x < 0.86:  # (appended rows keep the copies of the others: table_grown_since)
        nid = rng.randint(args.rows + 1, args.rows * 2)
        stmts.append(rng.choice([f"INSERT OR REPLACE INTO t VALUES ({nid}, {num()}, {num()}, 'n', {num()}, {nid // 2});",
                                 f"INSERT INTO t (a, b, c, d) VALUES ({num()}, {num()}, 'm', {num()});"]))
        q = f"SELECT id FROM t WHERE {where()};"
    elif x < 0.89:
        stmts += ["BEGIN;", f"UPDATE t SET b = {num()} WHERE {term()};", f"SELECT count(*) FROM t WHERE {where()};",
                  "ROLLBACK;"]
        q = f"SELECT id, b FROM t WHERE {where()};"
    else:
        q = f"SELECT id FROM t WHERE {where()} AND id > {rng.randint(0, args.rows)};"
    stmts.append(q)
sql = "\n".join(stmts) + "\n"


def run(method):
    env = dict(os.environ, MINIDB_FILTER_SCAN=method)
    return subprocess.run([args.bin, "--json"], input=sql, capture_output=True, text=True, env=env).stdout.split("\n")


def norm(v):
    if isinstance(v, bytes):
        return {"blob": v.hex()}
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return round(float(v), 9)
    return v


rows_out, cols_out = run("rows"), run("columns")
bad = sum(1 for a, b in zip(rows_out, cols_out) if a != b) + abs(len(rows_out) - len(cols_out))
for i, (a, b) in enumerate(zip(rows_out, cols_out)):
    if a != b:
        print("DIFF", stmts[i][:200] if i < len(stmts) else "?", "\n rows:   ", a[:200], "\n columns:", b[:200])
        break
lite_bad = 0
if args.sqlite:
    db = sqlite3.connect(":memory:", isolation_level=None)
    for i, st in enumerate(stmts):
        try:
            got = db.execute(st).fetchall()
            err = None
        except sqlite3.Error as ex:
            got, err = None, str(ex)
        if not st.startswith("SELECT") or i >= len(cols_out) or not cols_out[i]:
            continue
        mine = json.loads(cols_out[i])
        if err or not mine.get("ok"):
            lite_bad += (err is None) != (not mine.get("ok"))
            continue
        want = sorted(json.dumps([norm(v) for v in r]) for r in got)
        have = sorted(json.dumps([norm(v) for v in r]) for r in mine["rows"])
        if want != have:
            lite_bad += 1
            if lite_bad <= 2:
                print("SQLITE DIFF", st[:200], f"\n  minidb {len(have)} rows, sqlite {len(want)}")
print(f"{len(stmts)} statements, {sum(1 for s in stmts if s.startswith('SELECT'))} queries, {bad + lite_bad} differ"
      + (f" ({bad} between the methods, {lite_bad} from sqlite3)" if args.sqlite else ""))
sys.exit(1 if bad or lite_bad else 0)
