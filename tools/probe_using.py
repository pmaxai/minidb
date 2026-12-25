#!/usr/bin/env python3
"""Subqueries and views that join tables with USING, NATURAL and ON (inner
and LEFT joins), read by queries with conditions, joins, groups and orders:
they are merged into those (src/fold.c). Random ones against sqlite3: the
rows (how many are not in its order is counted), the names of the columns, errors.

usage: tools/probe_using.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TABLES = {"a": ["id", "x", "p"], "b": ["id", "x", "q"], "c": ["x", "y"], "d": ["id", "y", "p"]}


def setup(r, rows):
    out = ["CREATE TABLE a (id INTEGER PRIMARY KEY, x INT, p TEXT)", "CREATE TABLE b (id INT, x INT, q TEXT)", "CREATE TABLE c (x INT, y INT)", "CREATE TABLE d (id INTEGER PRIMARY KEY, y INT, p TEXT COLLATE NOCASE)"]
    small = lambda n: r.choice(["NULL"] + [str(i) for i in range(1, n)])
    for t, cols in TABLES.items():
        vals = []
        for i in range(1, r.randint(rows // 2, rows) + 1):
            row = [str(i) if c == "id" and t in "ad" else small(rows + 2) if c == "id" else r.choice(["NULL", "'u'", "'U'", "'v'", "'w%d'" % r.randint(0, 3)]) if c in "pq" else small(6) for c in cols]
            vals.append("(%s)" % ", ".join(row))
        out.append("INSERT INTO %s VALUES %s" % (t, ", ".join(vals)))
    for i in range(r.randint(0, 3)):
        t = r.choice(list(TABLES))
        out.append("CREATE INDEX i%d ON %s (%s)" % (i, t, ", ".join(r.sample(TABLES[t], r.choice([1, 1, 2])))))
    return out


def join(r, alias):
    """a join of 2 or 3 tables: its text, [(name to use, column)] and the columns of its *"""
    n = r.choice([2, 2, 2, 3])
    ts = [r.choice(list(TABLES)) for _ in range(n)]
    names = ["%s%d" % (alias, i) for i in range(n)]
    text = "%s AS %s" % (ts[0], names[0])
    star = list(TABLES[ts[0]])
    for t, a in zip(ts[1:], names[1:]):
        common = [c for c in TABLES[t] if c in star]
        kind = r.choice(["JOIN", "JOIN", "LEFT JOIN", "INNER JOIN"])
        k = r.random()
        if k < 0.25 and star.count(common[0] if common else "") < 2 and all(star.count(c) == 1 for c in common):
            text += " NATURAL %s %s AS %s" % (kind, t, a)
            merged = common
        elif k < 0.8 and [c for c in common if star.count(c) == 1]:
            merged = r.sample([c for c in common if star.count(c) == 1], 1) if r.random() < 0.7 else [c for c in common if star.count(c) == 1]
            text += " %s %s AS %s USING (%s)" % (kind, t, a, ", ".join(merged))
        else:
            merged = []
            text += " %s %s AS %s ON %s.%s = %s.%s" % (kind, t, a, r.choice(names[:names.index(a)]) if False else names[0], r.choice(TABLES[ts[0]]), a, r.choice(TABLES[t]))
        star += [c for c in TABLES[t] if c not in merged]
    return text, list(zip(names, ts)), star


def subquery(r):
    """(text, names of its columns)"""
    text, parts, star = join(r, r.choice("stuv"))
    k = r.random()
    if k < 0.3 and len(set(star)) == len(star):
        cols, names = "*", star
    elif k < 0.45:
        a, t = r.choice(parts)
        cols, names = a + ".*", list(TABLES[t])
    else:
        cols, names = [], []
        for i in range(r.randint(1, 4)):
            if r.random() < 0.4 and [c for c in star if star.count(c) == 1]:
                e = r.choice([c for c in star if star.count(c) == 1])
            else:
                a, t = r.choice(parts)
                e = "%s.%s" % (a, r.choice(TABLES[t]))
            if r.random() < 0.2:
                e = r.choice(["coalesce(%s, 0)", "%s + 1", "%s || '!'"]) % e
            cols.append("%s AS k%d" % (e, i))
            names.append("k%d" % i)
        cols = ", ".join(cols)
    where = ""
    if r.random() < 0.4:
        a, t = r.choice(parts)
        where = " WHERE %s.%s %s" % (a, r.choice(TABLES[t]), r.choice(["IS NOT NULL", "> 1", "IS NULL", "= 2", "<> 'u'"]))
    return "SELECT %s FROM %s%s" % (cols, text, where), names


def query(r, views):
    k = r.random()
    if views and k < 0.4:
        name, names = r.choice(views)
        src, al = name + " AS s", "s"
    else:
        text, names = subquery(r)
        src, al = "(%s) AS s" % text, "s"
        if k > 0.85:
            return "WITH s AS (%s) SELECT %s FROM s, a WHERE s.%s = a.id" % (text, ", ".join("s." + c for c in names), names[0]) if len(set(names)) == len(names) else text
        if k > 0.8:
            return text
    extra = ""
    if r.random() < 0.3:
        t = r.choice(list(TABLES))
        extra = r.choice([" JOIN %s AS z ON z.%s = s.%s", " LEFT JOIN %s AS z ON z.%s = s.%s"]) % (t, r.choice(TABLES[t]), r.choice(names))
        if r.random() < 0.4:
            both = [c for c in TABLES[t] if names.count(c) == 1]
            if both:
                extra = " JOIN %s AS z USING (%s)" % (t, both[0])
    cond = ""
    if r.random() < 0.6:
        cond = " WHERE s.%s %s" % (r.choice(names), r.choice(["IS NOT NULL", "> 1", "< 4", "IS NULL", "= 3", "IN (1, 2, 5)", "<> 'v'", "BETWEEN 1 AND 3", "= 'U'"]))
    c = "s." + r.choice(names)
    k = r.random()
    if k < 0.35:
        return "SELECT s.* FROM %s%s%s" % (src, extra, cond)
    if k < 0.55:
        return "SELECT %s, count(*), group_concat(s.%s) FROM %s%s%s GROUP BY 1" % (c, r.choice(names), src, extra, cond)
    if k < 0.75:
        some = ", ".join("s." + x for x in r.sample(names, r.randint(1, len(names))))
        return "SELECT %s FROM %s%s%s ORDER BY %s" % (some, src, extra, cond, r.choice([c, c + " DESC", some + " LIMIT 3"]))
    if k < 0.85:
        return "SELECT count(*), max(%s) FROM %s%s%s" % (c, src, extra, cond)
    return "SELECT * FROM %s%s%s" % (src, extra, cond)


def norm(v):
    return {"blob": v.hex()} if isinstance(v, bytes) else v


def pieces(rows, q):
    """the rows in any order, and what group_concat gives (with a LIMIT: texts that are equal in a NOCASE order)"""
    return sorted((str.lower if "LIMIT" in q else str)(json.dumps([sorted(v.split(",")) if isinstance(v, str) else v for v in x])) for x in rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=100)
    ap.add_argument("--rows", type=int, default=12)
    ap.add_argument("--show", type=int, default=5)
    args = ap.parse_args()
    total = errors = differ = order = 0
    for seed in range(args.seed, args.seed + args.rounds):
        r = random.Random(seed)
        pre, views = setup(r, args.rows), []
        for i in range(3):
            text, names = subquery(r)
            if len(set(names)) == len(names):
                pre.append("CREATE VIEW w%d AS %s" % (i, text))
                views.append(("w%d" % i, names))
        qs = [query(r, views) for _ in range(args.queries)]
        out = subprocess.run([args.bin, "--json"], input=";\n".join(pre + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        db = sqlite3.connect(":memory:")
        for s in pre:
            db.execute(s)
        if len(out) != len(pre) + len(qs):
            print("seed %d: %d answers for %d statements" % (seed, len(out), len(pre) + len(qs)))
            differ += 1
            continue
        for q, line in zip(qs, out[len(pre):]):
            total += 1
            got = json.loads(line)
            try:
                cur = db.execute(q)
                want, cols = [[norm(v) for v in x] for x in cur], [d[0] for d in cur.description]
            except sqlite3.Error as e:
                want, cols = str(e), []
            if isinstance(want, str) or not got["ok"]:
                errors += 1
                if isinstance(want, str) and not got["ok"]:
                    continue
            elif got["rows"] == want and got["columns"] == cols:
                continue
            elif got["columns"] == cols and (pieces(got["rows"], q) == pieces(want, q) or
                                             ("GROUP BY" in q and str(pieces(got["rows"], q)).lower() == str(pieces(want, q)).lower())):  # ('u' or 'U': the first row of the group)
                order += 1
                continue
            differ += 1
            if differ <= args.show:
                print("DIFF seed %d: %s;\n   %s\n   got  %s %s\n   want %s %s" % (seed, "; ".join(pre), q, got.get("columns"), str(got.get("rows", got))[:300], cols, str(want)[:300]))
    print("%d queries (%d errors), %d (%.1f%%) in another order, %d differ" % (total, errors, order, 100 * order / total, differ))
    return 1 if differ else 0


if __name__ == "__main__":
    sys.exit(main())
