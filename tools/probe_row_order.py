#!/usr/bin/env python3
"""The order of rows where the query leaves it open, against sqlite3, over
joins of small tables without indexes on the joined columns (and with some):
rows without ORDER BY, ties of an incomplete ORDER BY, group_concat and
json_group_array without ORDER BY, LIMIT. SQL does not fix it, but expected
answers taken from SQLite contain it. Lists the share that is equal and
the first differences; a difference as sets is wrong. Exit 1 on a wrong
answer.

usage: tools/probe_row_order.py [--bin B] [--seed S] [--rounds N] [--queries N] [--index SHARE] [--show N] [--rows N] [--subs SHARE]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
COLS = {"c": ["id", "name", "city"], "o": ["id", "cust", "item", "qty"], "t": ["oid", "tag", "w"], "e": ["eid", "boss", "nm"]}
ONS = {("c", "o"): "o.cust = c.id", ("o", "t"): "t.oid = o.id", ("c", "e"): "e.boss = c.id", ("o", "e"): "e.nm = o.item", ("c", "t"): "t.w = c.id"}


def setup(r, share, rows):
    out = ["CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT)", "CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, item TEXT, qty INT)",
           "CREATE TABLE t (oid INT, tag TEXT, w INT)", "CREATE TABLE e (eid INT, boss INT, nm TEXT)"]
    word = lambda n: "'%s%d'" % (r.choice("abcxyz"), r.randint(0, n))
    n = {"c": r.randint(2, max(3, rows // 3)), "o": r.randint(3, rows), "t": r.randint(3, rows), "e": r.randint(2, rows)}
    many = lambda t, row: "INSERT INTO %s VALUES %s" % (t, ", ".join(row(k) for k in range(1, n[t] + 1)))
    out.append(many("c", lambda k: "(%d, %s, 'city%d')" % (k, word(9), r.randint(0, 2))))
    out.append(many("o", lambda k: "(%d, %s, %s, %d)" % (k, r.choice(["NULL"] + [str(r.randint(1, n["c"] + 1))] * 9), word(3), r.randint(1, 5))))
    out.append(many("t", lambda k: "(%d, %s, %d)" % (r.randint(1, n["o"] + 1), word(4), r.randint(1, 6))))
    out.append(many("e", lambda k: "(%d, %s, %s)" % (r.randint(1, 50), r.choice(["NULL", str(r.randint(1, n["c"]))]), word(3))))
    for t, c in (("o", "cust"), ("t", "oid"), ("e", "boss"), ("c", "city"), ("o", "item")):
        if r.random() < share:
            out.append("CREATE INDEX %s_%s ON %s (%s)" % (t, c, t, c))
    return out


def source(r, t, share, ctes):
    """Table t, or for a share a subquery, view-like or grouped, that has its columns."""
    if r.random() >= share:
        return t
    cols = ", ".join(COLS[t])
    key = {"c": "id", "o": "id", "t": "tag", "e": "eid"}[t]
    sub = r.choice(["SELECT %s FROM %s" % (cols, t), "SELECT * FROM %s" % t, "SELECT %s FROM %s WHERE %s IS NOT NULL" % (cols, t, r.choice(COLS[t])),
                    "SELECT %s FROM %s ORDER BY %s" % (cols, t, r.choice(COLS[t])), "SELECT %s FROM %s ORDER BY %s DESC LIMIT 9" % (cols, t, cols),
                    "SELECT DISTINCT %s FROM %s" % (cols, t), "SELECT %s FROM %s GROUP BY %s" % (cols, t, cols),
                    "SELECT %s, %s FROM %s GROUP BY %s" % (key, ", ".join("max(%s) AS %s" % (c, c) for c in COLS[t] if c != key), t, key)])
    if key != COLS[t][0]:
        sub = sub.replace("SELECT tag, max(oid) AS oid", "SELECT max(oid) AS oid, tag")
    if r.random() < 0.4:
        ctes.append("w%d AS (%s)" % (len(ctes), sub))
        return "w%d AS %s" % (len(ctes) - 1, t)
    return "(%s) AS %s" % (sub, t)


def query(r, share):
    ts, ctes = [r.choice(["c", "c", "o"])], []
    sql = source(r, ts[0], share, ctes)
    for _ in range(r.choice([1, 1, 1, 2, 2, 3])):
        new = [(a, b) for a, b in ONS if (a in ts) != (b in ts)]
        if not new:
            break
        a, b = r.choice(new)
        x = b if a in ts else a
        on = ONS[(a, b)]
        if r.random() < 0.15:
            on += " AND %s > 1" % {"c": "c.id", "o": "o.qty", "t": "t.w", "e": "e.eid"}[x]
        if r.random() < 0.12:  # conditions that hold for a LEFT JOIN's row of NULLs, too
            other = r.choice(ts)
            on = r.choice([on.replace(" = ", " IS "), "(%s OR %s.%s IS NULL)" % (on, other, r.choice(COLS[other])),
                           "coalesce(%s.%s, 1) = 1 AND %s" % (other, r.choice(COLS[other]), on)])
        sql += r.choice([" JOIN ", " LEFT JOIN "]) + source(r, x, share, ctes) + " ON " + on
        ts.append(x)
    any_col = lambda: "%s.%s" % ((lambda t: (t, r.choice(COLS[t])))(r.choice(ts)))
    w = ""
    if r.random() < 0.4:
        w = " WHERE " + r.choice([any_col() + " IS NOT NULL", any_col() + " IS NULL", "coalesce(%s, 1) <> 2" % any_col(),
                                  "(%s > 1 OR %s IS NULL)" % (any_col(), any_col()), "%s.%s > 1" % (ts[0], {"c": "id", "o": "qty"}[ts[0]]), ts[0] + ".id = 2",
                                  ts[0] + ".id < 4", (lambda c: c + " <> 'a1'")(any_col())])
    with_ = "WITH " + ", ".join(ctes) + " " if ctes else ""
    k = r.random()
    if k < 0.35: # rows
        cols = r.choice(["*", ", ".join(any_col() for _ in range(r.randint(1, 4)))])
        end = r.choice(["", " LIMIT 3", " ORDER BY " + any_col(), " ORDER BY " + any_col() + " DESC", " ORDER BY " + any_col() + " LIMIT 4"])
        return with_ + "SELECT %s FROM %s%s%s" % (cols, sql, w, end)
    key = r.choice([ts[0] + ".id", ts[0] + ".id", any_col()])
    calls = ", ".join(r.choice(["group_concat(%s)", "group_concat(%s, '|')", "json_group_array(%s)", "count(%s)"]) % any_col() for _ in range(r.randint(1, 2)))
    end = r.choice(["", " ORDER BY " + key, " ORDER BY 1"])
    return with_ + "SELECT %s, %s FROM %s%s GROUP BY %s%s" % (r.choice([key, any_col()]), calls, sql, w, key, end)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--queries", type=int, default=40)
    ap.add_argument("--index", type=float, default=0.2)
    ap.add_argument("--rows", type=int, default=20)
    ap.add_argument("--subs", type=float, default=0, help="share of the tables that are subqueries or WITH tables")
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    total = same = wrong = shown = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        start = setup(r, a.index, a.rows)
        qs = [query(r, a.subs) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(start + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(start):]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in start:
            db.execute(s)
        for q, line in zip(qs, out):
            total += 1
            want = [list(x) for x in db.execute(q)]
            got = json.loads(line).get("rows")
            if got == want:
                same += 1
                continue
            flat = lambda rows: sorted(json.dumps([sorted(v.replace("|", ",").replace("[", "").replace("]", "").split(",")) if isinstance(v, str) else v for v in x]) for x in rows)
            if got is None or ("LIMIT" not in q and "GROUP BY" not in q and flat(got) != flat(want)):
                wrong += 1
                print("WRONG seed %d: %s\n  sqlite %s\n  minidb %s" % (seed, q, str(want)[:200], line[:200]))
            elif shown < a.show:
                shown += 1
                print("seed %d: %s %s\n  sqlite %s\n         %s\n  minidb %s" % (seed, [s[13:] for s in start if "INDEX" in s], q, str(want)[:200],
                      [x[3] for x in db.execute("EXPLAIN QUERY PLAN " + q)], str(got)[:200]))
    print("%d queries, %d wrong, %d (%.1f%%) in the same order" % (total, wrong, same, 100.0 * same / max(total, 1)))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
