#!/usr/bin/env python3
"""Correlated subqueries with bounds on a value, several equalities, or both
(subranges.c), against sqlite3: EXISTS and NOT EXISTS (… b.k = a.k AND
b.x > a.x), <> and BETWEEN, aggregates of the rows up to one (running sums
of integers, reals, big numbers), the next or last row before one (ORDER BY
x DESC LIMIT 1, with ties); LEFT JOIN … WHERE b.id IS NULL; sides of all types, NULLs, collations,
expressions, joins and WITH tables, in SELECT, WHERE, ORDER BY, groups and
UPDATE.

  tools/probe_sub_ranges.py [--bin ./minidb] [--rounds N] [--queries N] [--rows N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DECL = "(id INTEGER PRIMARY KEY, k INT, k2 TEXT, i INTEGER, f REAL, s TEXT, c TEXT COLLATE NOCASE, x, d TEXT, v INTEGER, g INTEGER)"


def rows_of(r, n, keys, vals):
    big = r.random() < 0.15
    out = []
    for i in range(1, n + 1):
        x = r.randint(-2, vals)
        out.append([i, r.choice([None] + [r.randint(0, keys)] * 15), r.choice("abcAB") + r.choice(["", "", "1"]), r.choice([None] + [x] * 12),
                    r.choice([None, x, x / 10, x + 0.1, x / 3, 1e15 * x if big else x / 100]), r.choice([None, str(x), f"k{x}", f"K{x % 50}", ""]),
                    r.choice([None, "abc"[x % 3] + str(x % 20), "ABC"[x % 3] + str(x % 20)]), r.choice([None, x, float(x), x + 0.5, str(x), f"k{x}"]),
                    "2026-%02d-%02d" % (x % 12 + 1, r.randint(1, 28)), r.choice([None, r.randint(-50, 50), r.randint(-50, 50), 2 ** 61 + x if big else x]), r.randint(0, 9)])
    return out


def outer_side(r, c):
    """What b's column c is compared with, of a."""
    e = {"id": ["a.id", "a.id", "a.id", "a.i", "a.f", "a.x", "a.id - 3", "a.s"], "i": ["a.i", "a.i", "a.i", "a.id", "a.f", "a.x", "a.i + 2", "a.s", "CAST(a.f AS INTEGER)"],
         "f": ["a.f", "a.f", "a.i", "a.x", "a.f * 2", "a.i / 2"], "s": ["a.s", "a.s", "a.s", "a.x", "a.i", "a.c", "lower(a.s)", "a.s || 'a'"], "c": ["a.c", "a.c", "a.s", "upper(a.c)"],
         "x": ["a.x", "a.x", "a.i", "a.s", "a.x + 0", "a.f"], "d": ["a.d", "a.d", "date(a.d, '-7 days')", "date(a.d, '+1 month')", "a.s"], "v": ["a.v", "a.v", "a.i", "a.v - 5"],
         "k": ["a.k", "a.k", "a.k", "a.k", "a.x", "a.f", "a.k + 1"], "k2": ["a.k2", "a.k2", "a.k2", "a.s", "a.c", "a.k"], "g": ["a.g", "a.g", "a.i"],
         "length(b.s)": ["length(a.s)", "a.g"], "b.i + 1": ["a.i", "a.x"], "abs(b.v)": ["abs(a.v)", "a.i"], "b.i % 7": ["a.g", "a.i % 7"]}[c]
    return r.choice(e)


def own(c):
    return c if "b." in c else "b." + c


def link(r, c, op):
    a, b = own(c), outer_side(r, c)
    if r.random() < 0.25:
        return f"{b} {({'<': '>', '<=': '>=', '>': '<', '>=': '<='}).get(op, op)} {a}"
    return f"{a} {op} {b}"


def where(r, kinds):
    """The terms, and the bounded column."""
    ts = [link(r, c, "=") for c in r.choice([[], ["k"], ["k"], ["k"], ["k"], ["k", "k2"], ["k", "k2"], ["k2"], ["g"], ["c"], ["s"], ["k", "g"], ["b.i % 7"]])]
    c = r.choice(["id", "id", "i", "i", "f", "s", "c", "x", "d", "d", "v", "length(b.s)", "b.i + 1", "abs(b.v)"])
    kind = r.choice(kinds if ts else [k for k in kinds if k])
    if kind == "one":
        ts.append(link(r, c, r.choice(["<", "<=", ">", ">="])))
    elif kind == "ne":
        ts.append(link(r, c, r.choice(["<>", "<>", "!="])))
    elif kind == "both":
        ts += [link(r, c, r.choice([">", ">="])), link(r, c, r.choice(["<", "<="]))]
    elif kind == "between":
        ts.append(f"{own(c)} BETWEEN {r.choice([outer_side(r, c), outer_side(r, c), '3'])} AND {outer_side(r, c)}")
    if r.random() < 0.35:
        ts.append(r.choice(["b.v > 0", "b.g < 7", "b.s LIKE 'k%'", "b.v IS NOT NULL", "b.i IN (1, 2, 3, 4, 5, 6)", "1 = 1", "b.g <> 3 AND b.v < 40", "b.c = 'A1'", "1 = 0"]))
    r.shuffle(ts)
    if r.random() < 0.04:
        ts.append(r.choice(["b.v < a.v + b.g", "b.g <> a.g", "(b.s = a.s OR b.i = 3)"]))
    return " AND ".join(ts), own(c)


FROM = ["t b"] * 8 + ["t b JOIN u ON u.id = b.g", "u CROSS JOIN t b ON u.i = b.g AND u.id < 12", "t b LEFT JOIN u ON u.id = b.i", "(SELECT * FROM t WHERE g > 1) b", "w b"]


def exists(r):
    ws, _ = where(r, ["", "one", "one", "one", "ne", "ne", "both", "between"])
    return f"EXISTS (SELECT {r.choice(['1', '*', 'b.id'])} FROM {r.choice(FROM)} WHERE {ws}{r.choice(['', '', '', ' LIMIT 1'])})"


def scalar(r):
    if r.random() < 0.35:
        ws, c = where(r, ["", "one", "one", "one", "both", "between"])
        order = c + r.choice([" DESC", " DESC", "", " ASC"])
        order += r.choice([", b.id", ", b.id DESC", ", b.v DESC, b.id", ", b.id", ", b.c, b.id DESC"])  # (which of two equal rows is first depends on the index read)
        return f"(SELECT {r.choice(['b.id', 'b.v', c, 'b.s', 'b.f', 'b.x', 'b.v + b.g'])} FROM {r.choice(FROM)} WHERE {ws} ORDER BY {order} LIMIT 1)"
    simple = ["count(*)", "count(b.v)", "sum(b.v)", "sum(b.f)", "avg(b.f)", "total(b.f)", "avg(b.v)", "sum(b.x)", "total(b.v)", "sum(b.v * b.g)", "sum(b.v) FILTER (WHERE b.g > 4)", "count(*) FILTER (WHERE b.g > 4)"]
    ends = ["max(b.v)", "min(b.f)", "max(b.s)", "min(b.x)", "max(b.id)", "lower(max(b.c))", "max(b.d)"]
    a = lambda s=simple + ends: r.choice(s)
    ws, _ = where(r, ["", "one", "one", "one", "ne", "both", "between"])
    e = r.choice([a(), a(), a(), a(), f"coalesce({a()}, -1)", f"{a()} + 1", f"{a()} || '/' || count(*)", f"CASE WHEN count(*) > 2 THEN {a()} ELSE 'few' END", "count(DISTINCT b.g)", "group_concat(b.id)"])
    return f"(SELECT {e} FROM {r.choice(FROM)} WHERE {ws})"


def query(r):
    with_ = "WITH w AS (SELECT * FROM t WHERE v < 45) "
    k = r.random()
    if k < 0.3:
        return with_ + f"SELECT a.id FROM o a WHERE {r.choice(['', 'NOT '])}{exists(r)} ORDER BY a.id"
    if k < 0.65:
        return with_ + f"SELECT a.id, {scalar(r)}, {r.choice([scalar, exists])(r)} FROM o a ORDER BY a.id"
    if k < 0.75:
        return with_ + f"SELECT a.id FROM o a WHERE {scalar(r)} {r.choice(['> 1', 'IS NULL', '= 0', '< a.v', 'IN (1, 2, 3)', '= a.v'])} ORDER BY a.id"
    if k < 0.85:
        return with_ + f"SELECT a.g, count(*), max({scalar(r)}), sum({exists(r)}) FROM o a GROUP BY a.g ORDER BY a.g"
    if k < 0.93:
        return with_ + f"SELECT a.id, u.id, {scalar(r)} FROM o a LEFT JOIN u ON u.id = a.i WHERE {exists(r)} OR a.g = 1 ORDER BY a.id, u.id"
    if k < 0.97:  # the rows without one (joinearly.c none_wanted)
        ws, c = where(r, ["", "one", "one", "one", "ne", "both", "between"])
        more = r.choice(["", "", " LEFT JOIN u ON u.id = b.g", " JOIN u ON u.id = a.i", " LEFT JOIN u ON u.id = a.g AND u.i > 3"])
        return with_ + f"SELECT count(*), sum(a.id), min(a.id), max(a.v) FROM o a LEFT JOIN {r.choice(['t', 't', 't', 'w'])} b ON {ws}{more} WHERE {r.choice(['b.id', 'b.id', c, 'b.k', 'b.d', 'b.v'])} IS NULL{r.choice(['', '', ' AND a.g < 8', ' OR a.g = 1'])}"
    return with_ + f"SELECT a.id, {scalar(r)} AS n FROM o a ORDER BY n DESC, a.id LIMIT 20"


def change(r):
    e = r.choice([scalar(r), exists(r)]).replace("w b", "t b").replace("a.", "o.").replace("group_concat", "count")
    own = "b.v" not in e and "o.v" not in e  # (else SQLite may read v as it was, in an automatic index made before)
    return r.choice([f"UPDATE o SET v = {e} WHERE g < 8", f"DELETE FROM o WHERE {e} AND g = 2"] + [f"UPDATE t AS o SET v = {e} WHERE o.id < 300"] * own)


def told(q, rows):
    """min(b.x) of 1 and 1.0 is the one that the index read has first."""
    if "min(b.x)" not in q:
        return repr(rows)
    return repr([[int(v) if isinstance(v, float) and v == v and abs(v) < 1e15 and v == int(v) else v for v in row] for row in rows])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=1500)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = bad = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        load = []
        keys, vals = r.choice([3, 20, 100, 400]), r.choice([5, 40, 300])
        for t, n in (("t", a.rows), ("o", a.rows // 4), ("u", 30)):
            load.append(f"CREATE TABLE {t} {DECL}")
            rows = rows_of(r, n, keys, vals)
            for i in range(0, n, 1000):
                load.append(f"INSERT INTO {t} VALUES " + ", ".join("(" + ", ".join("NULL" if v is None else repr(v) for v in row) + ")" for row in rows[i:i + 1000]))
        load += [i for i in ["CREATE INDEX tk ON t (k)", "CREATE INDEX tki ON t (k, i)", "CREATE INDEX td ON t (d)", "CREATE INDEX tk2 ON t (k, k2, id)", "CREATE INDEX tc ON t (c)"] if r.random() < 0.4]
        for s in load:
            lite.execute(s)
        qs = [query(r) if r.random() < 0.93 else change(r) for _ in range(a.queries)]
        p = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True)
        out = p.stdout.splitlines()
        if p.returncode or len(out) != len(load) + len(qs):
            n = len(out) - len(load)
            print(f"seed {seed}: exit code {p.returncode} at {qs[n] if 0 <= n < len(qs) else '?'}\n{p.stderr[-3000:]}")
            return 1
        for q, line in zip(qs, out[len(load):]):
            total += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in lite.execute(q).fetchall()]
            except sqlite3.Error as e:
                failed += 1
                if got["ok"]:
                    bad += 1
                    print(f"seed {seed}: {q}\n  minidb {line[:300]}\n  sqlite {e}")
                continue
            if told(q, got.get("rows", [])) != told(q, want) and not ("group_concat" in q and got["ok"]):
                bad += 1
                rows = got.get("rows") or []
                i = next((i for i, (x, y) in enumerate(zip(rows, want)) if repr(x) != repr(y)), min(len(rows), len(want)))
                print(f"seed {seed}: {q}\n  minidb {str(rows[i:i + 3])[:300]} {line[:120] if not got['ok'] else ''}\n  sqlite {str(want[i:i + 3])[:300]}")
        if bad > 5:
            break
    print(f"{total} queries, {failed} fail in both, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
