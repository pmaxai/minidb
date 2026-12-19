#!/usr/bin/env python3
"""Subqueries that never run (empty outer tables, false WHERE, LIMIT 0,
CASE branches not taken, UPDATE/DELETE matching no row) must still report
their binding errors, as SQLite does when it prepares the statement
(except below `x AND 0`, which SQLite's parser folds to 0 first).
Random statements with valid and broken subqueries in every position are
compared with SQLite: error or not, and the rows (sorted) when both run.

usage: tools/probe_unrun.py [--bin ./minidb] [--seed 1] [--n 600]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

SETUP = [
    "CREATE TABLE a(id INTEGER PRIMARY KEY, x, y);",
    "CREATE TABLE b(id INTEGER PRIMARY KEY, x, z);",
    "CREATE TABLE e(id INTEGER PRIMARY KEY, x, w);",
    "INSERT INTO a VALUES (1, 1, 'p'), (2, 2, 'q'), (3, NULL, 'r');",
    "INSERT INTO b VALUES (1, 1, 10), (2, 3, 30);",
]
COLS = {"a": ["id", "x", "y"], "b": ["id", "x", "z"], "e": ["id", "x", "w"]}


def inner(rng, outer):
    """A subquery body; sometimes broken, sometimes correlated."""
    t = rng.choice(["a", "b", "e", "nosuch_t"])
    cols = COLS.get(t, ["x"])
    col = rng.choice(cols + ["bad_c"] if rng.random() < 0.3 else cols)
    res = rng.choice([col, f"count({col})", f"max({col})", f"{col}, {col}" if rng.random() < 0.2 else col,
                      f"nosuch_fn({col})" if rng.random() < 0.2 else col])
    where = ""
    r = rng.random()
    if r < 0.3 and outer:
        oc = rng.choice(COLS[outer] + ["bad_o"] if rng.random() < 0.2 else COLS[outer])
        where = f" WHERE {t}.{cols[0]} = {outer}.{oc}" if t in COLS else f" WHERE x = {outer}.{oc}"
    elif r < 0.5:
        where = f" WHERE {rng.choice(cols)} > 1"
    elif r < 0.6:
        where = f" WHERE {cols[0]} IN (SELECT {rng.choice(['x', 'id', 'bad_n'])} FROM {rng.choice(['b', 'e'])})"
    q = f"SELECT {res} FROM {t}{where}"
    if rng.random() < 0.1:
        q += f" UNION SELECT {rng.choice(['1', 'bad_u'])}"
    return q


def statement(rng):
    outer = rng.choice(["a", "e", "e", "b"])
    sub = inner(rng, outer)
    kind = rng.random()
    cond = rng.choice(["", " WHERE 0", " WHERE id > 100", " WHERE 1"])
    if kind < 0.12:
        return f"UPDATE {outer} SET x = ({sub}){rng.choice([' WHERE 0', ''])};" if outer == "e" else \
            f"UPDATE {outer} SET x = ({sub}) WHERE 0;"
    if kind < 0.22:
        return f"DELETE FROM {outer} WHERE {rng.choice(['0 AND ', ''])}x IN ({sub});" if outer == "e" else \
            f"DELETE FROM {outer} WHERE 0 AND x IN ({sub});"
    pos = rng.choice(["col", "where", "exists", "in", "case", "order", "having", "on", "limit0", "cte", "from"])
    if pos == "col":
        return f"SELECT id, ({sub}) FROM {outer}{cond};"
    if pos == "where":
        return f"SELECT id FROM {outer} WHERE x = ({sub});"
    if pos == "exists":
        # not `… AND 0`: SQLite's parser folds it away, minidb runs the left side first
        return f"SELECT id FROM {outer} WHERE {rng.choice(['', 'NOT '])}EXISTS ({sub}){rng.choice(['', ' AND id > 100', ' AND 1'])};"
    if pos == "in":
        return f"SELECT id FROM {outer}{cond or ' WHERE 1'} AND x IN ({sub});"
    if pos == "case":
        return f"SELECT CASE WHEN {rng.choice(['0', '1', 'id > 1'])} THEN ({sub}) END FROM {outer};"
    if pos == "order":
        return f"SELECT id FROM {outer}{cond} ORDER BY ({sub}), id;"
    if pos == "having":
        return f"SELECT x, count(*) FROM {outer} GROUP BY x HAVING count(*) > ({sub});"
    if pos == "on":
        return f"SELECT {outer}.id FROM {outer} JOIN b AS j ON j.id = {outer}.id AND j.x = ({sub});"
    if pos == "limit0":
        return f"SELECT id, ({sub}) FROM {outer} LIMIT 0;"
    if pos == "cte":
        return f"WITH c AS (SELECT id, x FROM {outer}{cond}) SELECT id, (SELECT count(*) FROM ({sub})) FROM c;"
    return f"SELECT id FROM (SELECT * FROM {outer}{cond}) AS s WHERE x IN ({sub});"


def norm(v):
    return round(v, 9) if isinstance(v, float) else v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=600)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    stmts = [statement(rng) for _ in range(args.n)]
    con = sqlite3.connect(":memory:")
    for s in SETUP:
        con.execute(s)
    script = "\n".join(SETUP + stmts) + "\n"
    out = subprocess.run([args.bin, "--json"], input=script.encode(), capture_output=True)
    lines = out.stdout.decode().splitlines()[len(SETUP):]
    if out.returncode != 0 or len(lines) != len(stmts):
        print(f"minidb failed: rc={out.returncode}, {len(lines)} lines for {len(stmts)} statements")
        print(out.stderr.decode()[-2000:])
        return 1
    bad = 0
    for s, line in zip(stmts, lines):
        got = json.loads(line)
        try:
            cur = con.execute(s)
            exp_rows = sorted((tuple(norm(v) for v in r) for r in cur.fetchall()), key=repr)
            exp_ok = True
        except sqlite3.Error as e:
            exp_ok, exp_rows = False, str(e)
        same = got["ok"] == exp_ok
        if same and exp_ok and "rows" in got:
            same = sorted((tuple(norm(v) for v in r) for r in got["rows"]), key=repr) == exp_rows
        if not same:
            bad += 1
            if bad <= 10:
                print(f"DIFF {s}\n  sqlite: {exp_ok} {exp_rows}\n  minidb: {line[:300]}")
    print(f"{len(stmts)} statements, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
