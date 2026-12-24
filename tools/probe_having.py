#!/usr/bin/env python3
"""HAVING with terms on GROUP BY keys, which become part of WHERE (having.c),
against sqlite3: plain and expression keys, names of result columns, NOCASE
keys, joins and LEFT JOINs, correlated subqueries, with and without
indexes, sums that overflow in groups a term drops. Columns that are not keys are
left out: whose row they come from is open.

usage: tools/probe_having.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

BIG = 2 ** 62


def script(rng):
    n, m = rng.choice([30, 300, 3000]), rng.choice([5, 40])
    out = ["CREATE TABLE t(id INTEGER PRIMARY KEY, k INTEGER, r REAL, c TEXT%s, x, v INTEGER, big INTEGER);" % rng.choice(["", " COLLATE NOCASE"]),
           "CREATE TABLE d(id INTEGER PRIMARY KEY, name TEXT, g INTEGER);"]
    rows = []
    for i in range(1, n + 1):
        rows.append("(%d, %s, %s, %s, %s, %d, %s)" % (
            i, rng.choice([rng.randint(0, m), rng.randint(0, m), "NULL"]), rng.choice(["0.5", "1.0", "2.0", "-1.5", "NULL"]),
            rng.choice(["'a'", "'A'", "'b'", "'B '", "''", "NULL"]), rng.choice(["1", "2", "'1'", "'x'", "NULL", "2.5"]),
            rng.randint(-50, 50), rng.choice(["NULL", "1", "2", "3"] + [str(BIG)] * (rng.random() < 0.1))))
    out.append("INSERT INTO t VALUES %s;" % ", ".join(rows))
    out.append("INSERT INTO d VALUES %s;" % ", ".join("(%d, 'n%d', %s)" % (i, i % 4, rng.choice(["NULL", "0", "1", "2"])) for i in range(0, m + 3, rng.choice([1, 2]))))
    for ix in ("t(k)", "t(c)", "t(k, r)", "t(r)", "d(g)", "t(k % 3)"):
        if rng.random() < 0.4:
            out.append("CREATE INDEX i%d ON %s;" % (len(out), ix))
    if rng.random() < 0.5:
        out.append("ANALYZE;")
    return out, m


KEYS = ["t.k", "t.r", "t.c", "t.x", "t.k % 3", "t.k + 1", "coalesce(t.k, -1)", "t.c || 'z'", "t.id % 7"]
JOINED = ["d.id", "d.name", "d.g", "upper(d.name)"]


def term(rng, keys, m):
    k = rng.choice(keys)
    if rng.random() < 0.35:
        return rng.choice(["count(*) > 2", "sum(t.v) > 0", "max(t.v) IS NOT NULL", "min(t.id) < 20", "count(*) > %d" % rng.randint(0, 9),
                           "%s = max(%s)" % (k, k), "random() IS NOT NULL", "count(DISTINCT t.v) > 1"])
    c = rng.choice(["0", "1", "2", "'1'", "'a'", "'A'", "'n1'", "0.5", "NULL", str(rng.randint(0, m))])
    return rng.choice(["{k} = {c}", "{k} IS NOT NULL", "{k} IS NULL", "{k} > {c}", "{k} <= {c}", "{k} IN ({c}, 1, 'b')", "{k} BETWEEN 0 AND {c}",
                       "NOT {k} = {c}", "{k} LIKE 'a%'", "({k} = {c} OR {k} IS NULL)", "{k} + 1 > {c}", "typeof({k}) = 'integer'", "{k} = {c} COLLATE NOCASE",
                       "{k} IN (SELECT id FROM d)", "CASE WHEN {k} > {c} THEN 1 ELSE 0 END", "({k} = {c} OR count(*) > 3)", "abs({k}) = {c}",
                       "{k} NOT IN ({c}, 7)", "{k} <> {c}", "1", "0"]).format(k=k, c=c)


def query(rng, m):
    join = rng.choice(["", "", " JOIN d ON d.id = t.k", " LEFT JOIN d ON d.id = t.k", " LEFT JOIN d ON d.id = t.k AND d.g = 1"])
    pool = KEYS + (JOINED * 2 if join else [])
    keys = rng.sample(pool, rng.choice([1, 1, 1, 2, 2, 3]))
    aggs = rng.sample(["count(*)", "sum(t.v)", "max(t.v)", "min(t.id)", "sum(t.big)", "avg(t.v)", "total(t.r)", "count(t.x)"], rng.choice([0, 1, 1, 2]))
    names = ["g%d" % i for i in range(len(keys))]
    cols = ["%s AS %s" % x for x in zip(keys, names)] + aggs
    group = [rng.choice([k, k, n, str(i + 1)]) for i, (k, n) in enumerate(zip(keys, names))]
    where = rng.choice(["", "", " WHERE t.v > -20", " WHERE t.id < 25 OR t.k = 3", " WHERE t.id IN (SELECT id FROM d)"])
    having = rng.choice([" AND ", " AND ", " AND ", " OR "]).join(term(rng, keys * 2 + names, m) for _ in range(rng.choice([1, 1, 2, 3])))
    q = "SELECT %s FROM t%s%s GROUP BY %s HAVING %s" % (", ".join(cols), join, where, ", ".join(group), having)
    r = rng.random()
    if r < 0.1:
        return "SELECT count(*), sum(g0) FROM (%s)" % q
    if r < 0.2:
        return "SELECT d.id, (SELECT count(*) || '/' || sum(t.v) FROM t GROUP BY t.k HAVING t.k = d.id) FROM d"
    if r < 0.25:
        return "SELECT d.id FROM d WHERE EXISTS (SELECT 1 FROM t GROUP BY t.k HAVING t.k = d.id AND count(*) > %d)" % rng.randint(0, 9)
    if r < 0.5:
        return q + " ORDER BY " + ", ".join(names) + rng.choice(["", " LIMIT 4", " LIMIT 3 OFFSET 2"])
    return q


def canon(rows):
    """(text in lower case: which of a NOCASE group's is shown is open)"""
    return sorted((tuple((type(v).__name__, round(v, 9) if isinstance(v, float) else v.lower() if isinstance(v, str) else v) for v in r) for r in rows), key=repr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=150)
    a = ap.parse_args()
    asked = failed = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        rng = random.Random(seed)
        setup, m = script(rng)
        db = sqlite3.connect(":memory:")
        for s in setup:
            db.execute(s)
        qs = [query(rng, m) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input="\n".join(setup + [q + ";" for q in qs]) + "\n", capture_output=True, text=True).stdout.splitlines()[len(setup):]
        if len(out) != len(qs):
            print("seed %d: %d answers for %d queries" % (seed, len(out), len(qs)))
            differ += 1
        for q, line in zip(qs, out):
            asked += 1
            got = json.loads(line)
            try:
                want = canon(db.execute(q).fetchall())
            except sqlite3.Error as e:
                want = str(e)
            # (which groups are summed up at all, and so overflow, is open)
            if (isinstance(want, str) and not got["ok"]) or want == "integer overflow" or (not got["ok"] and got["error"]["message"] == "integer overflow"):
                failed += 1
            elif isinstance(want, str) or not got["ok"] or canon(got["rows"]) != want:
                differ += 1
                if differ <= 10:
                    print("seed %d: %s\n  minidb %s\n  sqlite %s" % (seed, q, line[:300], str(want)[:300]))
    print("%d queries, %d fail, %d differ" % (asked, failed, differ))
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
