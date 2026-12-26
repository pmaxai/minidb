#!/usr/bin/env python3
"""Where an index stored in the file ends for a value, against sqlite3.

The file has 8 bytes of each value, so texts with the same start, large
integers and close reals are told apart by reading rows (cold_edge.c).
A table of 4500 to 9000 rows of such values (web addresses, times, names in
mixed case, NULLs), random indexes (one to three columns, NOCASE,
expressions, partial, UNIQUE), and per process one query: equality, lists,
bounds, ORDER BY … LIMIT along an index, min() and max(), joins with a
small table; between them changes, so that some rows are newer than the
indexes. Every answer must be sqlite3's.

  tools/probe_cold_ends.py [--bin ./minidb] [--rounds N] [--steps N] [--seed N]
"""
import argparse
import os
import random
import re
import sqlite3
import subprocess
import sys
import tempfile
import json

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
COLS = ["url", "at", "name", "big", "r", "k", "b"]


def value(r, c, new=False):
    if r.random() < 0.05:
        return "NULL"
    n = r.randint(1, 3000) if r.random() < 0.9 else r.randint(1, 20)
    if c == "url":
        return f"'https://example.com/item/{n}'"
    if c == "at":
        return f"'2026-{n % 3 + 1:02d}-{n % 28 + 1:02d} {n % 24:02d}:{n % 60:02d}:00'"
    if c == "name":
        return "'" + "".join(x.upper() if r.random() < 0.3 else x for x in f"customer_{n}") + "'"
    if c == "big":
        return str(9007199254740992 + n // 3) if n % 2 else str(n % 100)
    if c == "r":
        return f"({n % 5} + {n % 40} * 2.220446049250313e-16)" if n % 3 else str(n % 7)
    if c == "b":
        return f"x'00010203040506{n % 256:02x}{n % 7:02x}'"
    return str(n % 12)


def item(r):
    c = r.choice(COLS)
    if c == "name" and r.random() < 0.5:
        return "name COLLATE NOCASE"
    if c in ("name", "url") and r.random() < 0.4:
        return f"lower({c})"
    return c


def index(r, i):
    items = [item(r) for _ in range(r.choice([1, 1, 2, 2, 3]))]
    if len(set(items)) < len(items):
        items = items[:1]
    where = r.choice(["", "", "", " WHERE k < 6", " WHERE at IS NOT NULL", " WHERE k = 3"])
    unique = ", id)" if r.random() < 0.2 else ")"
    return f"CREATE {'UNIQUE ' if unique != ')' else ''}INDEX i{i} ON t ({', '.join(items)}{unique}{where}"


def term(r, c):
    n = r.random()
    col, coll = c, ""
    if c == "name" and n < 0.5:
        coll = " COLLATE NOCASE"
    elif c in ("name", "url") and n > 0.8:
        col = f"lower({c})"
    v = value(r, c)
    if col != c and v != "NULL":
        v = v.lower()
    k = r.random()
    if k < 0.4:
        return f"{col} = {v}{coll}"
    if k < 0.5:
        return f"{col}{coll} IN ({', '.join(value(r, c) for _ in range(r.randint(1, 30)))})"
    if k < 0.75:
        return f"{col} {r.choice(['<', '<=', '>', '>='])} {v}{coll}"
    if k < 0.9:
        w = value(r, c)
        return f"{col}{coll} >{r.choice(['', '='])} {min(v, w)} AND {col}{coll} <{r.choice(['', '='])} {max(v, w)}"
    return f"{c} IS NOT NULL"


def query(r):
    terms = [term(r, r.choice(COLS)) for _ in range(r.choice([0, 1, 1, 2, 2]))]
    if r.random() < 0.3:
        terms.append(r.choice(["k < 6", "at IS NOT NULL", "k = 3"]))
    where = " WHERE " + " AND ".join(terms) if terms else ""
    o = r.choice(COLS)
    coll = " COLLATE NOCASE" if o == "name" and r.random() < 0.6 else ""
    k = r.random()
    if k < 0.25:
        return f"SELECT count(*), sum(id) FROM t{where}", True
    if k < 0.6:
        d = r.choice(["", " DESC"])
        return f"SELECT id, {o} FROM t{where} ORDER BY {o}{coll}{d}, id{r.choice(['', d])} LIMIT {r.choice([1, 3, 20, 100])}", True
    if k < 0.7:
        return f"SELECT id FROM t{where} ORDER BY id{r.choice(['', ' DESC'])} LIMIT {r.choice([1, 3, 20])}", True
    if k < 0.85:
        return f"SELECT {r.choice(['min', 'max'])}({o}{coll}) FROM t{where}", not coll
    v = [c for c in ("url", "at", "name", "big") if r.random() < 0.5] or ["url"]
    on = " AND ".join(f"t.{c} = s.{c}" for c in v)
    return f"SELECT s.id, t.id FROM s JOIN t ON {on} WHERE s.id < {r.choice([5, 30])} ORDER BY 1, 2", True


def change(r):
    k = r.random()
    if k < 0.4:
        rows = ", ".join("(" + ", ".join(value(r, c) for c in COLS) + ")" for _ in range(r.choice([1, 1, 5, 40])))
        return f"INSERT INTO t ({', '.join(COLS)}) VALUES {rows}"
    if k < 0.75:
        c = r.choice(COLS)
        lo = r.randint(1, 9000)
        return f"UPDATE t SET {c} = {value(r, c)} WHERE id BETWEEN {lo} AND {lo + r.choice([0, 0, 5, 60])}"
    lo = r.randint(1, 9000)
    return f"DELETE FROM t WHERE id BETWEEN {lo} AND {lo + r.choice([0, 3, 30])}"


def own_mistake(lite, q, want):
    """With an index in another collation than ORDER BY's, IN (…) and a LIMIT
    sqlite3 may leave out first rows that it shows without the LIMIT."""
    m = re.match(r"(.*) LIMIT (\d+)(?: OFFSET (\d+))?$", q, re.S)
    if not m or " IN (" not in q:
        return False
    skip = int(m[3] or 0)
    return [list(x) for x in lite.execute(m[1]).fetchall()][skip:skip + int(m[2])] != want


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--steps", type=int, default=120)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    binary = os.path.abspath(a.bin)
    total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "x.db")

            def both(sql, rows):
                nonlocal total
                total += 1
                p = subprocess.run([binary, "--json", path], input=";\n".join(sql) + ";", capture_output=True, text=True)
                if p.returncode:
                    sys.exit(f"seed {seed}: {sql[-1][:400]}\n  exit {p.returncode}\n{p.stderr[-3000:]}")
                got = [json.loads(x) for x in p.stdout.splitlines()]
                for q, g in zip(sql, got):
                    try:
                        want = [list(x) for x in lite.execute(q).fetchall()]
                    except sqlite3.Error as e:
                        want = str(e)
                    if g["ok"] == isinstance(want, str) or (rows and g["rows"] != [[{"blob": x.hex()} if isinstance(x, bytes) else x for x in w] for w in want] and not own_mistake(lite, q, want)):
                        sys.exit(f"seed {seed}: {q[:600]}\n  minidb {str(g)[:300]}\n  sqlite {str(want)[:300]}")

            decl = "(id INTEGER PRIMARY KEY, url TEXT, at TEXT, name TEXT, big INTEGER, r REAL, k INTEGER, b BLOB)"
            setup = [f"CREATE TABLE t {decl}", f"CREATE TABLE s {decl}"]
            n = r.randint(4500, 9000)
            for t, m in (("t", n), ("s", 40)):
                for i in range(0, m, 1500):
                    rows = ", ".join("(" + ", ".join(value(r, c) for c in COLS) + ")" for _ in range(min(1500, m - i)))
                    setup.append(f"INSERT INTO {t} ({', '.join(COLS)}) VALUES {rows}")
            setup += [index(r, i) for i in range(r.randint(2, 6))]
            both(setup, False)
            for step in range(a.steps):
                if r.random() < 0.2:
                    both([change(r)], False)
                else:
                    q, rows = query(r)
                    both([q], rows)
    print(f"{total} processes, 0 differ")


if __name__ == "__main__":
    main()
