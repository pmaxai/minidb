#!/usr/bin/env python3
"""Differential tester: random tables and queries run in minidb and in
SQLite (Python's sqlite3, allowed for tools by SPEC hard rule 2); prints
every query whose result differs.

  python3 tools/difftest.py [--seeds N] [--queries N] [--bin ./minidb]

Results are compared as sorted lists of rows (order is not checked), with
floats rounded to 9 significant digits. Errors only need to agree on
ok/error, not on the message.
"""
import argparse
import json
import math
import os
import random
import sqlite3
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

TEXTS = ["'a'", "'B'", "'abc'", "'Abc'", "''", "' x '", "'10'", "'2.5'", "'straße'", "'Äpfel'", "'a%b'", "'_'"]


def lit(rnd):
    k = rnd.random()
    if k < 0.15:
        return "NULL"
    if k < 0.5:
        return str(rnd.randint(-20, 20))
    if k < 0.7:
        return str(rnd.choice([0.5, -1.25, 3.0, 2.5, 100.75, -0.5]))
    return rnd.choice(TEXTS)


def col(rnd):
    return rnd.choice(["a", "b", "c", "d"])


def expr(rnd, depth=0):
    k = rnd.random()
    if depth > 2 or k < 0.25:
        return col(rnd) if rnd.random() < 0.6 else lit(rnd)
    e = lambda: expr(rnd, depth + 1)
    if k < 0.40:
        return f"({e()} {rnd.choice(['+', '-', '*', '/', '%'])} {e()})"
    if k < 0.50:
        return f"({e()} {rnd.choice(['=', '<>', '<', '<=', '>', '>=', 'IS', 'IS NOT'])} {e()})"
    if k < 0.56:
        return f"({e()} {rnd.choice(['AND', 'OR'])} {e()})"
    if k < 0.60:
        return f"(NOT {e()})"
    if k < 0.66:
        f = rnd.choice(["abs", "length", "upper", "lower", "typeof", "hex", "quote", "trim", "ltrim"])
        return f"{f}({e()})"
    if k < 0.72:
        f = rnd.choice(["coalesce", "ifnull", "nullif", "max", "min", "instr"])
        return f"{f}({e()}, {e()})"
    if k < 0.76:
        return f"substr({e()}, {rnd.randint(-3, 4)}, {rnd.randint(0, 4)})"
    if k < 0.80:
        return f"CAST({e()} AS {rnd.choice(['INTEGER', 'REAL', 'TEXT', 'NUMERIC'])})"
    if k < 0.85:
        return f"CASE WHEN {e()} THEN {e()} ELSE {e()} END"
    if k < 0.89:
        return f"({e()} BETWEEN {e()} AND {e()})"
    if k < 0.93:
        return f"({e()} IN ({e()}, {e()}, {e()}))"
    if k < 0.96:
        pat = rnd.choice(["'%a%'", "'A_c'", "'%'", "'a'", "'ab%'", "'%.5'"])
        return f"({e()} LIKE {pat})"
    return f"({e()} || {e()})"


def query(rnd):
    k = rnd.random()
    where = f" WHERE {expr(rnd)}" if rnd.random() < 0.5 else ""
    if k < 0.6:
        cols = ", ".join(expr(rnd) for _ in range(rnd.randint(1, 3)))
        return f"SELECT {cols} FROM t{where}"
    if k < 0.85:
        g = col(rnd)
        agg = rnd.choice(["count(*)", f"count({col(rnd)})", f"sum({col(rnd)})", f"total({col(rnd)})",
                          f"min({expr(rnd)})", f"max({expr(rnd)})", f"avg({col(rnd)})", f"count(DISTINCT {col(rnd)})"])
        having = f" HAVING {agg} > {rnd.randint(0, 3)}" if rnd.random() < 0.3 else ""
        return f"SELECT {g}, {agg} FROM t{where} GROUP BY {g}{having}"
    return f"SELECT DISTINCT {expr(rnd)} FROM t{where}"


def norm(v):
    if isinstance(v, float):
        if math.isnan(v):
            return "nan"
        return float(f"{v:.9g}") + 0.0  # -0.0 prints as 0.0 in JSON
    if isinstance(v, bytes):
        return {"blob": v.hex()}
    if isinstance(v, dict) and "blob" in v:
        return {"blob": v["blob"].lower()}
    return v


def key(row):
    return json.dumps(row, sort_keys=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seeds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=100)
    ap.add_argument("--bin", default=os.path.join(REPO, "minidb"))
    ap.add_argument("--max-print", type=int, default=15)
    args = ap.parse_args()
    diffs = total = 0
    for seed in range(args.seeds):
        rnd = random.Random(seed)
        setup = ["CREATE TABLE t(a INTEGER, b TEXT, c REAL, d)"]
        rows = ", ".join(f"({lit(rnd)}, {lit(rnd)}, {lit(rnd)}, {lit(rnd)})" for _ in range(rnd.randint(0, 12)))
        if rows:
            setup.append(f"INSERT INTO t VALUES {rows}")
        qs = [query(rnd) for _ in range(args.queries)]
        con = sqlite3.connect(":memory:")
        for s in setup:
            con.execute(s)
        stmts = setup + qs
        r = subprocess.run([args.bin, "--json"], input=";\n".join(stmts) + ";\n", capture_output=True, text=True)
        out = r.stdout.splitlines()
        if len(out) != len(stmts):
            print(f"seed {seed}: {len(out)} lines for {len(stmts)} statements; stderr: {r.stderr[:300]}")
            diffs += 1
            continue
        for q, line in zip(qs, out[len(setup):]):
            total += 1
            mine = json.loads(line)
            try:
                ref = [[norm(v) for v in row] for row in con.execute(q).fetchall()]
                ref_ok = True
            except Exception as e:  # noqa: BLE001 - any SQLite error
                ref, ref_ok = str(e), False
            if mine["ok"] != ref_ok:
                ok = False
            elif not ref_ok:
                ok = True
            else:
                got = [[norm(v) for v in row] for row in mine["rows"]]
                ok = sorted(map(key, got)) == sorted(map(key, ref))
            if not ok:
                diffs += 1
                if diffs <= args.max_print:
                    print(f"seed {seed}: {q}\n  minidb: {line[:300]}\n  sqlite: {str(ref)[:300]}")
    print(f"{total} queries, {diffs} differences")
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(main())
