#!/usr/bin/env python3
"""The first groups, or different rows, in the order of a key that no index
has: GROUP BY … ORDER BY key … LIMIT k and SELECT DISTINCT … ORDER BY key …
LIMIT k (src/topkeys.c: only rows with the k best keys are looked at). Keys
of all types with NULLs, -0.0, long texts with equal beginnings, collations,
mixed kinds, computed ones; WHERE that lets few or many rows through; ORDER BY
with DESC, NULLS, COLLATE; some thousand rows, vs sqlite3 (-0.0 is written 0.0 here), the
order of the rows included.

usage: tools/probe_top_groups.py [--bin ./minidb] [--seed 1] [--rounds 6] [--queries 150]"""
import argparse
import json
import os
import random
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from two_sqlites import both  # noqa: E402

KEYS = ["i", "j", "x", "s", "u", "d", "m", "c", "id"]


def table(r):
    n = r.choice([4200, 6000, 9000])
    kinds = r.choice([40, 300, 3000])
    word = lambda k: "'%s%d'" % (r.choice(["", "", "customer number ", "https://example.org/", "a", "A"]), k)
    mixed = lambda k: r.choice([str(k), str(k), "%d.5" % k, "NULL", "'%d'" % k, "X'%02x'" % (k % 256)]) if r.random() < 0.02 else str(k)
    nulls = r.random() < 0.6
    some = lambda s, p=0.02: "NULL" if nulls and r.random() < p else s
    make = ["CREATE TABLE t(id INTEGER PRIMARY KEY, i INTEGER, j INTEGER, x REAL, s TEXT, u TEXT, d TEXT, m, c TEXT COLLATE NOCASE)"]
    order = r.choice(["up", "down", "none", "none"])
    rows = []
    prefix = r.choice(["", "customer number ", "k"])
    for k in range(n):
        v = k * kinds // n if order == "up" else (n - k) * kinds // n if order == "down" else r.randrange(kinds)
        rows.append("(%d,%s,%s,%s,%s,%s,%s,%s,%s)" % (
            k + 1, some(str(v - kinds // 3)), some(str(r.randrange(kinds))), some(r.choice(["%d.25" % (v - 20), "-0.0", "0.0", "%de15" % v]) if r.random() < 0.05 else "%d.5" % (v - 20)),
            some("'%s%d'" % (prefix, v)), some(word(r.randrange(kinds))), some("'20%02d-%02d-%02d'" % (v // 365 % 40, v // 30 % 12 + 1, v % 28 + 1)), mixed(v), some(word(v))))
    for at in range(0, n, 500):
        make.append("INSERT INTO t VALUES " + ",".join(rows[at:at + 500]))
    if r.random() < 0.4:
        make.append("CREATE INDEX t1 ON t(%s)" % r.choice(["j", "u", "x, i", "d"]))
    if r.random() < 0.2:
        make.append("DELETE FROM t WHERE id % 7 = 3")
    return make


def where(r):
    if r.random() < 0.4:
        return ""
    one = lambda: r.choice(["i > %d" % r.randrange(-20, 50), "j < %d" % r.randrange(1, 400), "id > %d" % r.randrange(5000), "id < %d" % r.randrange(9000), "s LIKE '%1%'", "u LIKE 'a%'", "x > 0", "i % 3 = 1", "d >= '2003'", "c = 'a7'",
                            "i IS NOT NULL", "j IS NULL", "m <> 5", "length(u) > 4", "s > u", "i IN (1, 2, 3, 50, 51, 52, 700, 701)", "j = 7", "id % 100 = 5", "EXISTS (SELECT 1 FROM t z WHERE z.id = t.j)", "x < (SELECT avg(x) FROM t)"])
    return " WHERE " + r.choice([" AND ", " AND ", " OR "]).join(one() for _ in range(r.choice([1, 1, 2])))


def query(r):
    key = lambda: r.choice(KEYS[:-1] if r.random() < 0.95 else KEYS)
    def term(k):
        p = r.random()
        return k if p < 0.8 else r.choice(["i / 7", "i % 50", "j + 1", "i * 2 - j", "abs(i)", "substr(d, 1, 7)", "upper(s)", "x * 2", "-i", "j / 2.0", "s || ''", "coalesce(i, 0)"])
    by = [term(key()) for _ in range(r.choice([1, 1, 1, 2, 2, 3]))]
    by = list(dict.fromkeys(by))
    lead = r.randrange(len(by))
    aggs = [r.choice(["count(*)", "sum(j)", "max(id)", "min(u)", "avg(x)", "count(DISTINCT j % 5)", "group_concat(id)", "min(id)", "total(i)", "max(d)"]) for _ in range(r.choice([0, 1, 2]))]
    rest = [i for i in range(len(by)) if i != lead]
    r.shuffle(rest)
    tail = lambda: r.choice(["", "", " DESC"]) + r.choice(["", "", "", "", " NULLS FIRST", " NULLS LAST"])
    name = lambda i: r.choice([by[i], str(i + 1)]) + r.choice(["", "", "", "", "", " COLLATE NOCASE", " COLLATE BINARY"])
    order = [name(lead) + tail()]
    if aggs and r.random() < 0.2:
        order.append(str(len(by) + 1) + tail())
    order += [name(i) + tail() for i in rest]
    limit = " LIMIT %s" % r.choice(["1", "3", "5", "7", "10", "20", "50", "300", "5 OFFSET 3", "10 OFFSET 40", "2 OFFSET 1", "0", "-1"])
    if r.random() < 0.3:
        return "SELECT DISTINCT %s FROM t%s ORDER BY %s%s" % (", ".join(by), where(r), ", ".join(order if not aggs else [o for o in order if not o.startswith(str(len(by) + 1))]), limit)
    having = r.choice(["", "", "", "", " HAVING count(*) > %d" % r.randrange(1, 9)])
    return "SELECT %s FROM t%s GROUP BY %s%s ORDER BY %s%s" % (", ".join(by + aggs), where(r), ", ".join(by), having, ", ".join(order), limit)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--queries", type=int, default=150)
    args = ap.parse_args()
    bad = versions = 0
    ids = lambda v: ",".join(sorted(v.split(","))) if isinstance(v, str) and "," in v else v  # (group_concat's order is free in large tables)
    same = lambda v: round(v, 9) or 0.0 if isinstance(v, float) else ids(v)
    for rnd in range(args.rounds):
        r = random.Random("%d/%d" % (args.seed, rnd))
        made = table(r)
        qs = [query(r) for _ in range(args.queries)]
        out = subprocess.run([args.bin, "--json"], input=";\n".join(made + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(made + qs):
            print("PROBLEM: %d answers for %d statements" % (len(out), len(made + qs)))
            return 1
        shown = 0
        for q, line, (new, old) in list(zip(made + qs, out, both(made + qs)))[len(made):]:
            m = json.loads(line)
            new, old = [None if isinstance(x, str) else [[same(v) for v in row] for row in x] for x in (new, old)]
            got = [[same(v) for v in row] for row in m["rows"]] if m["ok"] else None
            loose = lambda rows: rows if rows is None or "COLLATE" not in q and "GROUP BY c" not in q and "c" not in q.split("FROM")[0] else sorted(json.dumps(x).lower() for x in rows)
            if loose(got) == loose(new):
                continue
            if new != old:
                versions += 1
                continue
            bad += 1
            shown += 1
            if shown <= 4:
                print("round %d: %s\n  minidb %s\n  sqlite %s" % (rnd, q, str(got if m["ok"] else m["error"]["message"])[:300], str(new)[:300]))
    print("%d queries, %d differ (%d where the versions of SQLite part)" % (args.rounds * args.queries, bad, versions))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
