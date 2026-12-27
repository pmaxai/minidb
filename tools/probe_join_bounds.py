#!/usr/bin/env python3
"""Joins with more conditions than the one that finds a level's rows, against
sqlite3: src/joinbounds.c tests them on the column's copy, hash tables of
several equalities (hashjoin.c) find the rows by all of them, and scalar
subqueries by several keys are answered for all rows at once (subranges.c).

Two or three tables with columns of small and large integers, reals, texts
that differ late or only in case, blobs, or all mixed, with NULLs; ON and
WHERE with one to four of: equalities of columns and expressions, IS, <, <=,
>, >=, <>, BETWEEN from either side, constants; JOIN, LEFT JOIN, CROSS JOIN;
rows, counts, sums, groups, LIMIT; the same in EXISTS and scalar subqueries.

    python3 tools/probe_join_bounds.py [--bin ./minidb] [--seed 1] [--rounds 30] [--rows 300]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LONG = "same start "
KINDS = {
    "few": lambda r: str(r.randint(0, 5)), "some": lambda r: str(r.randint(-40, 40)), "real": lambda r: r.choice(["%.1f" % r.uniform(-9, 9), "%d.0" % r.randint(-5, 5), "-0.0", "1e300", "-1e300"]),
    "wide": lambda r: r.choice(["9223372036854775807", "-9223372036854775808", "9007199254740993", "9007199254740992", "4611686018427387904", str(r.randint(-5, 5))]),
    "number": lambda r: r.choice([str(r.randint(-5, 5)), "%d.5" % r.randint(-5, 5), "%d.0" % r.randint(-5, 5)]),
    "text": lambda r: "'%s'" % r.choice(["a", "b", "ab", "B", "", LONG + r.choice("abAB"), str(r.randint(0, 5))]), "blob": lambda r: "x'%s'" % r.choice(["61", "00", "ff"]),
}
KINDS["any"] = lambda r: KINDS[r.choice(["few", "real", "text", "blob", "wide"])](r)
TYPES = ["", "", " INT", " INT", " REAL", " TEXT", " NUMERIC", " TEXT COLLATE NOCASE"]


def side(r, t, cols):
    c = "%s.%s" % (t, r.choice(cols))
    k = r.random()
    return c if k < 0.8 else "%s %s %s" % (c, r.choice("+-"), r.choice(["1", "2", "0.5"])) if k < 0.95 else "coalesce(%s, 1)" % c


def term(r, x, y, cols):
    a, b = side(r, x, cols), side(r, y, cols)
    if r.random() < 0.5:
        a, b = b, a
    k = r.random()
    if k < 0.35:
        return "%s = %s" % (a, b)
    if k < 0.4:
        return "%s IS %s" % (a, b)
    if k < 0.75:
        return "%s %s %s" % (a, r.choice(["<", "<=", ">", ">=", "<>"]), b)
    if k < 0.85:
        return "%s BETWEEN %s AND %s" % (a, b, side(r, r.choice([x, y]), cols))
    if k < 0.95:
        return "%s %s %s" % (side(r, x, cols), r.choice(["<", ">", "=", "<>"]), KINDS[r.choice(["few", "some", "real", "text"])](r))
    return "%s = %s%s" % (a, b, " COLLATE NOCASE")


def query(r, cols):
    ts = ["a", "b", "c"][:r.choice([2, 2, 2, 3])]
    key = r.choice(cols)
    frm = "t a"
    for i in range(1, len(ts)):
        on = [term(r, ts[r.randrange(i)], ts[i], cols) for _ in range(r.choice([1, 1, 2, 3]))]
        if r.random() < 0.7:
            on.insert(r.randint(0, len(on)), "%s.%s = %s.%s" % (ts[i], key, ts[i - 1], key))
        frm += " %s u %s ON %s" % (r.choice(["JOIN", "JOIN", "JOIN", "LEFT JOIN", "CROSS JOIN"]), ts[i], " AND ".join(on))
    where = " WHERE " + " AND ".join(term(r, ts[0], ts[-1], cols) for _ in range(r.randint(1, 2))) if r.random() < 0.35 else ""
    k = r.random()
    if k < 0.2:
        link = " AND ".join(term(r, "a", "b", cols) for _ in range(r.randint(1, 3)))
        sub = r.choice(["EXISTS (SELECT 1 FROM u b WHERE %s)", "(SELECT b.id FROM u b WHERE a.x = b.x AND %s)", "(SELECT b.y FROM u b WHERE a.x = b.x AND a.id = b.id AND %s)", "(SELECT count(*) FROM u b WHERE %s)",
                        "(SELECT max(b.id) FROM u b WHERE a.x = b.x AND %s)"]) % link
        return "SELECT a.id, %s FROM t a" % sub, True
    if k < 0.45:
        return "SELECT count(*), count(%s.id), min(%s.id), sum(%s.id) FROM %s%s" % (ts[-1], ts[-1], ts[0], frm, where), True
    if k < 0.6:
        return "SELECT %s.id, count(*), count(%s.%s) FROM %s%s GROUP BY 1" % (ts[0], ts[-1], cols[0], frm, where), True
    ids = ", ".join(t + ".id" for t in ts)
    if k < 0.7:
        return "SELECT %s FROM %s%s ORDER BY %s LIMIT %d" % (ids, frm, where, ids, r.randint(1, 30)), True
    return "SELECT %s FROM %s%s" % (ids, frm, where), False


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=30)
    ap.add_argument("--queries", type=int, default=30)
    ap.add_argument("--rows", type=int, default=300)
    a = ap.parse_args()
    total = wrong = other = skipped = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        cols = ["x", "y", "z", "id"]
        kinds = [r.choice(["few", "few", "some", "some", "real", "wide", "number", "text", "any"]) for _ in "xyz"]
        types = [r.choice(TYPES) for _ in "xyz"]
        load = []
        for t in "tu":
            n = r.choice([5, 40, a.rows, a.rows, 2 * a.rows])
            n = min(n, 60) if "few" not in kinds else n
            load.append("CREATE TABLE %s (id INTEGER PRIMARY KEY, %s)" % (t, ", ".join(c + ty for c, ty in zip("xyz", types))))
            cell = lambda k: "NULL" if r.random() < 0.05 else KINDS[k](r)
            load.append("INSERT INTO %s (x, y, z) VALUES %s" % (t, ", ".join("(%s)" % ", ".join(cell(k) for k in kinds) for _ in range(n))))
            if r.random() < 0.4:
                load.append("CREATE INDEX %s_i ON %s (%s)" % (t, t, r.choice(["x", "y", "x, y", "z, x"])))
        lite = sqlite3.connect(":memory:")
        for s in load:
            lite.execute(s)
        pick = [query(r, cols) for _ in range(a.queries)]
        want = []
        for q, ordered in pick:
            steps = [0]

            def tick():
                steps[0] += 1
                return steps[0] > 400

            lite.set_progress_handler(tick, 100000)
            try:
                want.append((q, ordered, [list(x) for x in lite.execute(q)]))
            except sqlite3.OperationalError:
                skipped += 1
            lite.set_progress_handler(None, 0)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + [w[0] for w in want]) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        for i, (q, ordered, rows) in enumerate(want):
            total += 1
            got = json.loads(out[i]) if i < len(out) else {"error": "no answer"}
            mine = got.get("rows")
            as_json = lambda v: {"blob": v.hex()} if isinstance(v, bytes) else v
            rows = [[as_json(v) for v in row] for row in rows]
            if mine == rows:
                continue
            one_of_several = "(SELECT b." in q and mine is not None and [x[0] for x in mine] == [x[0] for x in rows]  # (which one: a matter of the order)
            if one_of_several or (not ordered and mine is not None and sorted(map(json.dumps, mine)) == sorted(map(json.dumps, rows))):
                other += 1
                continue
            wrong += 1
            at = next((j for j, (g, w) in enumerate(zip(mine or [], rows)) if g != w), -1)
            print("WRONG seed %d (%s; %s): %s\n  %d rows, minidb %s, first at %d: sqlite %s minidb %s" % (
                seed, ", ".join(kinds), ",".join(types), q, len(rows), len(mine) if mine is not None else str(got)[:150], at, str(rows[at] if rows else [])[:100], str(mine[at] if mine else [])[:100]))
    print("%d joins (%d too slow for sqlite3), %d wrong, %d in another order" % (total, skipped, wrong, other))
    sys.exit(1 if wrong or other > total // 20 + 3 else 0)


if __name__ == "__main__":
    main()
