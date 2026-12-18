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
import re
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
    """Returns (sql, ordered): ordered queries are compared row by row."""
    k = rnd.random()
    where = f" WHERE {expr(rnd)}" if rnd.random() < 0.5 else ""
    if k < 0.40:
        cols = ", ".join(expr(rnd) for _ in range(rnd.randint(1, 3)))
        return f"SELECT {cols} FROM t{where}", False
    if k < 0.58:
        g = col(rnd)
        agg = rnd.choice(["count(*)", f"count({col(rnd)})", f"sum({col(rnd)})", f"total({col(rnd)})",
                          f"min({expr(rnd)})", f"max({expr(rnd)})", f"avg({col(rnd)})", f"count(DISTINCT {col(rnd)})"])
        having = f" HAVING {agg} > {rnd.randint(0, 3)}" if rnd.random() < 0.3 else ""
        return f"SELECT {g}, {agg} FROM t{where} GROUP BY {g}{having}", False
    if k < 0.64:
        return f"SELECT DISTINCT {expr(rnd)} FROM t{where}", False
    if k < 0.76:
        # ORDER BY every output column: ties are identical rows, so the
        # order (and the rows LIMIT keeps) is fully determined.
        n = rnd.randint(1, 3)
        cols = ", ".join(expr(rnd) for _ in range(n))
        order = ", ".join(f"{i + 1}{rnd.choice(['', ' DESC', ' ASC'])}" for i in range(n))
        lim = f" LIMIT {rnd.randint(0, 6)}" if rnd.random() < 0.6 else ""
        if lim and rnd.random() < 0.4:
            lim += f" OFFSET {rnd.randint(0, 4)}"
        return f"SELECT {cols} FROM t{where} ORDER BY {order}{lim}", True
    if k < 0.88:
        jt = rnd.choice(["JOIN", "LEFT JOIN", "JOIN", "CROSS JOIN"])
        on = "" if jt == "CROSS JOIN" else f" ON {rnd.choice(['t.a = u.x', 't.b = u.y', 't.d = u.x', 't.a < u.x'])}"
        jw = f" WHERE {expr(rnd).replace('(a', '(t.a')}" if rnd.random() < 0.2 else ""
        cols = rnd.choice(["t.a, u.y", "t.*, u.*", "u.x, t.c, t.b", "count(*)", "t.d, u.x + t.a"])
        return f"SELECT {cols} FROM t {jt} u{on}{jw}", False
    sub = rnd.choice([
        f"SELECT a, (SELECT count(*) FROM u WHERE u.x = t.a) FROM t{where}",
        f"SELECT b FROM t WHERE a IN (SELECT x FROM u)",
        f"SELECT b FROM t WHERE a NOT IN (SELECT x FROM u WHERE x IS NOT NULL)",
        f"SELECT a, d FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.y = t.b)",
        f"SELECT (SELECT max(x) FROM u), {expr(rnd)} FROM t{where}",
        f"SELECT a FROM t UNION SELECT x FROM u",
        f"SELECT b FROM t EXCEPT SELECT y FROM u",
        f"SELECT a, b FROM t INTERSECT SELECT x, y FROM u",
        f"SELECT s FROM (SELECT {expr(rnd)} AS s FROM t) WHERE s IS NOT NULL",
        f"WITH w AS (SELECT a, b, {expr(rnd)} AS e FROM t{where}) SELECT e, count(*) FROM w GROUP BY e",
        f"WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < {rnd.randint(0, 6)}) "
        f"SELECT n, (SELECT count(*) FROM t WHERE a > n) FROM r",
        f"SELECT CASE {expr(rnd)} WHEN {lit(rnd)} THEN {expr(rnd)} WHEN {lit(rnd)} THEN 'w2' ELSE {expr(rnd)} END FROM t",
        f"SELECT t.a, count(u.x), group_concat(u.y) FROM t LEFT JOIN u ON t.a = u.x GROUP BY t.a",
        f"SELECT {rnd.choice(['round', 'iif', 'replace', 'instr', 'nullif', 'ifnull'])}"
        f"({expr(rnd)}, {expr(rnd)}{', ' + expr(rnd) if rnd.random() < 0.5 else ''}) FROM t",
        f"SELECT total({col(rnd)}), avg({col(rnd)}), group_concat({col(rnd)}, '-') FROM t{where}",
        f"SELECT a FROM t WHERE a IN (SELECT x FROM u WHERE x > {rnd.randint(-3, 3)}) OR b IN (SELECT y FROM u)",
    ])
    return sub, False


def dml(rnd):
    k = rnd.random()
    where = f" WHERE {expr(rnd)}" if rnd.random() < 0.8 else ""
    if k < 0.45:
        sets = ", ".join(f"{c} = {expr(rnd)}" for c in rnd.sample(["a", "b", "c", "d"], rnd.randint(1, 2)))
        return f"UPDATE t SET {sets}{where}"
    if k < 0.7:
        return f"DELETE FROM t{where}"
    if k < 0.85:
        return f"INSERT INTO t VALUES ({lit(rnd)}, {lit(rnd)}, {lit(rnd)}, {lit(rnd)})"
    return "INSERT INTO t (a, b) SELECT x, y FROM u"


# A REAL printed with 15+ digits after the point, anywhere in a text.
REALTEXT = re.compile(r"\d+\.\d{15,}(e[+-]\d+)?")


def norm(v):
    if isinstance(v, str):
        # SPEC: REAL -> TEXT uses the shortest round-trip digits; SQLite
        # 3.53 prints 17 digits when 15 do not round-trip. Same number,
        # so compare the canonical (shortest) form.
        return REALTEXT.sub(lambda m: repr(float(m.group())), v)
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
        setup = ["CREATE TABLE t(a INTEGER, b TEXT, c REAL, d)", "CREATE TABLE u(x INTEGER, y TEXT)"]
        rows = ", ".join(f"({lit(rnd)}, {lit(rnd)}, {lit(rnd)}, {lit(rnd)})" for _ in range(rnd.randint(0, 12)))
        if rows:
            setup.append(f"INSERT INTO t VALUES {rows}")
        urows = ", ".join(f"({rnd.choice([lit(rnd), str(rnd.randint(-3, 3))])}, {lit(rnd)})"
                          for _ in range(rnd.randint(0, 6)))
        if urows:
            setup.append(f"INSERT INTO u VALUES {urows}")
        qs = [query(rnd) for _ in range(args.queries)]
        # Then changes, each followed by a full snapshot of t.
        for _ in range(args.queries // 10):
            qs.append((dml(rnd), None))
            qs.append(("SELECT * FROM t", False))
        con = sqlite3.connect(":memory:", isolation_level=None)
        for s in setup:
            con.execute(s)
        stmts = setup + [q for q, _ in qs]
        r = subprocess.run([args.bin, "--json"], input=";\n".join(stmts) + ";\n", capture_output=True, text=True)
        out = r.stdout.splitlines()
        if len(out) != len(stmts):
            print(f"seed {seed}: {len(out)} lines for {len(stmts)} statements; stderr: {r.stderr[:300]}")
            diffs += 1
            continue
        for (q, ordered), line in zip(qs, out[len(setup):]):
            total += 1
            mine = json.loads(line)
            try:
                cur = con.execute(q)
                ref = [[norm(v) for v in row] for row in cur.fetchall()]
                ref_ok = True
            except Exception as e:  # noqa: BLE001 - any SQLite error
                ref, ref_ok = str(e), False
            if mine["ok"] != ref_ok:
                ok = False
            elif not ref_ok:
                ok = True
            elif ordered is None:  # a change: compare the row count
                ok = mine.get("changes") == con.execute("SELECT changes()").fetchone()[0]
            else:
                got = [[norm(v) for v in row] for row in mine["rows"]]
                if ordered:
                    ok = list(map(key, got)) == list(map(key, ref))
                else:
                    ok = sorted(map(key, got)) == sorted(map(key, ref))
            if not ok:
                diffs += 1
                if diffs <= args.max_print:
                    print(f"seed {seed}: {q}\n  minidb: {line[:300]}\n  sqlite: {str(ref)[:300]}")
    print(f"{total} queries, {diffs} differences")
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(main())
