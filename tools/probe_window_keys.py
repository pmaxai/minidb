#!/usr/bin/env python3
"""Window functions by keys of every kind against sqlite3: src/winkeys.c
sorts the rows by numbers that stand for the values.

Columns of integers (small, wide, at both ends of 64 bits), reals (of both
signs, infinite, -0.0), the two mixed, short and long texts that differ late,
texts equal but for case or trailing blanks, blobs, all mixed; with NULLs.
PARTITION BY and ORDER BY of 0 to 3 of them with DESC, NULLS FIRST / LAST and
COLLATE; the ranks, neighbours, running and whole aggregates, one to three
windows in a query, over a table, a join or groups.

    python3 tools/probe_window_keys.py [--bin ./minidb] [--seed 1] [--rounds 60]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WIDE = [-9223372036854775808, -9223372036854775807, 9223372036854775807, 9223372036854775806, 0, -1, 1, 9007199254740993, 9007199254740992, -9007199254740993]
LONG = "the same beginning of every text "
KINDS = {
    "small": lambda r: str(r.randint(0, 6)), "wide": lambda r: str(r.choice(WIDE)), "spread": lambda r: str(r.randint(-10**12, 10**12) // 10**r.randint(0, 12)),
    "real": lambda r: r.choice(["%.2f" % r.uniform(-9, 9), "1.0", "-0.0", "0.0", "1e300", "-1e300", "9e999", "-9e999", "5e-324", "0.1"]),
    "number": lambda r: r.choice([str(r.randint(-3, 3)), "%.1f" % r.randint(-3, 3), "0.5"]), "exact": lambda r: r.choice([str(r.choice(WIDE)), "9007199254740992.0", "9223372036854775808.0", "0.0"]),
    "short": lambda r: "'%s'" % "".join(r.choice("ab") for _ in range(r.randint(0, 4))), "long": lambda r: "'%s%s'" % (LONG, "".join(r.choice("ab") for _ in range(r.randint(0, 3)))),
    "cases": lambda r: "'%s%s'" % (r.choice(["ab", "Ab", "AB", "b", "B"]), " " * r.randint(0, 2)), "blob": lambda r: "x'%s'" % r.choice(["", "00", "0001", "ff", "6162"]),
}
KINDS["any"] = lambda r: KINDS[r.choice(["small", "real", "short", "blob", "wide"])](r)
CALLS = ["row_number()", "rank()", "dense_rank()", "percent_rank()", "cume_dist()", "ntile(3)", "lag(id)", "lead(id, 2, -1)", "first_value(id)", "last_value(id)", "nth_value(id, 2)",
         "count(*)", "sum(id)", "min(id)", "max(id)", "avg(id)", "count(b)", "group_concat(id)", "min(c)", "max(b)"]


def window(r, cols):
    part = ["%s%s" % (r.choice(cols), r.choice(["", "", "", " COLLATE NOCASE"])) for _ in range(r.choice([0, 1, 1, 2]))]
    order = ["%s%s%s%s" % (r.choice(cols), r.choice(["", "", "", " COLLATE NOCASE", " COLLATE RTRIM"]), r.choice(["", " DESC"]), r.choice(["", "", " NULLS FIRST", " NULLS LAST"])) for _ in range(r.choice([0, 1, 1, 2, 3]))]
    if r.random() < 0.4:
        order.append(r.choice(["id", "id DESC"]))
    frame = r.choice(["", "", "", " ROWS UNBOUNDED PRECEDING", " ROWS BETWEEN 2 PRECEDING AND CURRENT ROW", " RANGE BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING", " GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING"])
    return "(%s%s%s)" % ("PARTITION BY " + ", ".join(part) + " " if part else "", "ORDER BY " + ", ".join(order) if order else "", frame)


def query(r):
    k = r.random()
    source, cols, more = "t", ["a", "b", "c", "a + 0"], ""
    if k < 0.15:
        source, cols = "t JOIN u ON u.k = t.id % 3", ["a", "b", "c", "u.v"]
    elif k < 0.25:
        source, cols, more = "(SELECT min(id) AS id, a, b, max(c) AS c FROM t GROUP BY a, b)", ["a", "b", "c"], ""
    same = window(r, cols)
    calls = ["%s OVER %s" % (r.choice(CALLS), same if r.random() < 0.5 else window(r, cols)) for _ in range(r.randint(1, 3))]
    if r.random() < 0.3:
        more = " WHERE id %% %d < 2" % r.randint(2, 5)
    return "SELECT id, %s FROM %s%s ORDER BY id" % (", ".join(calls), source, more)


def close(x, y):
    if isinstance(x, float) and isinstance(y, float):
        return x == y or abs(x - y) <= 1e-12 * max(abs(x), abs(y))
    return x == y and type(x) is type(y)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    a = ap.parse_args()
    total = wrong = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n = r.choice([0, 1, 7, 40, 250, 250, 600])
        kinds = [r.choice(list(KINDS)) for _ in range(3)]
        cell = lambda k: "NULL" if r.random() < 0.1 else KINDS[k](r)
        load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b, c%s)" % r.choice(["", "", " TEXT", " COLLATE NOCASE", " REAL"]), "CREATE TABLE u (k INTEGER PRIMARY KEY, v)", "INSERT INTO u VALUES (0, 1.5), (1, 'x')"]
        rows = ["(%d, %s)" % (i + 1, ", ".join(cell(k) for k in kinds)) for i in range(n)]
        load += ["INSERT INTO t VALUES " + ", ".join(rows)] if rows else []
        if r.random() < 0.3:
            load.append("CREATE INDEX t_a ON t (%s)" % r.choice(["a", "a, b", "b, c"]))
        lite = sqlite3.connect(":memory:")
        for s in load:
            lite.execute(s)
        qs = [query(r) for _ in range(25)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, q in enumerate(qs):
            total += 1
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            try:
                want = json.loads(json.dumps([[v.hex() if isinstance(v, bytes) else v for v in row] for row in lite.execute(q)]))
            except sqlite3.Error as e:
                failed += 1
                if "rows" in got:
                    wrong += 1
                    print("WRONG seed %d: %s\n  sqlite %s" % (seed, q, e))
                continue
            rows = got.get("rows")
            if rows is not None:
                rows = [[v["blob"].lower() if isinstance(v, dict) and "blob" in v else v for v in row] for row in rows]
            if rows is not None and len(rows) == len(want) and all(close(x, y) for g, w in zip(rows, want) for x, y in zip(g, w)):
                continue
            wrong += 1
            at = next((j for j, (g, w) in enumerate(zip(rows or [], want)) if not all(map(close, g, w))), -1)
            print("WRONG seed %d (%s): %s\n  row %d: sqlite %s\n          minidb %s" % (seed, ", ".join(kinds), q, at, str(want[at] if want else want)[:200], str(rows[at] if rows else got)[:200]))
    print("%d window queries, %d errors in both, %d wrong" % (total, failed, wrong))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
