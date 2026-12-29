#!/usr/bin/env python3
"""WITH RECURSIVE in all shapes: several first and several recursive selects,
UNION and UNION ALL between them, ORDER BY (terms, COLLATE, NULLS), LIMIT and
OFFSET inside, columns with collations and types, the rows read once or
twice, with conditions, joined, in subqueries of other queries. Random
queries over small trees and graphs vs sqlite3; the rows' order is compared too
when the query reads the recursion alone. An error on one side only counts, too.

usage: tools/probe_recursion.py [--bin ./minidb] [--seed 1] [--rounds 5] [--queries 800]"""
import argparse
import json
import os
import random
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from two_sqlites import both  # noqa: E402

TEXTS = ["TEXT", "TEXT COLLATE NOCASE", "TEXT COLLATE RTRIM", "", "VARCHAR(9)"]
NUMBERS = ["INTEGER", "INTEGER", "REAL", "NUMERIC", "TEXT", ""]
FEW = "r.n < 4"


def tables(r):
    out = ["CREATE TABLE tree(id %s, up %s, name %s)" % (r.choice(["INTEGER PRIMARY KEY", "INTEGER", "TEXT"]), r.choice(NUMBERS), r.choice(TEXTS)),
           "CREATE TABLE edge(a %s, b %s, w %s)" % (r.choice(TEXTS), r.choice(TEXTS), r.choice(NUMBERS))]
    names = ["a", "A", "b", "B", "b ", "c", "C ", "d", "é", "É"]
    out.append("INSERT INTO tree VALUES " + ",".join("(%d,%s,'%s')" % (i, "NULL" if i < 3 else str(r.randrange(1, i)), r.choice(names)) for i in range(1, 13)))
    out.append("INSERT INTO edge VALUES " + ",".join("('%s','%s',%s)" % (r.choice(names), r.choice(names), r.choice(["1", "2", "3", "NULL", "2.5"])) for _ in range(10)))
    if r.random() < 0.5:
        out.append("CREATE INDEX i1 ON tree(up)")
    if r.random() < 0.5:
        out.append("CREATE INDEX i2 ON edge(a, b)")
    return out


def tree(r):
    x = r.choice(["name", "name", "upper(name)", "name || ''", "name COLLATE NOCASE", "+name"])
    first = ["SELECT id, %s, 0 FROM tree WHERE %s" % (x, r.choice(["up IS NULL", "id = 1", "id IN (2, 1)", "id > 9", "name = 'a'"]))]
    if r.random() < 0.25:
        first.append(r.choice(["SELECT 1, 'A', 0", "VALUES (2, 'b', 0)", "SELECT id, lower(name), 0 FROM tree WHERE id = 3"]))
    step = []
    for _ in range(1 if r.random() < 0.8 else 2):
        y = r.choice(["t.name", "t.name", "r.p || t.name", "r.p", "upper(r.p)", "t.name COLLATE NOCASE", "'x'"])
        step.append(r.choice(["SELECT t.id, %s, r.n + 1 FROM tree t JOIN r ON t.up = r.k WHERE %s" % (y, FEW),
                              "SELECT t.id, %s, r.n + 1 FROM r, tree t WHERE t.up = r.k AND %s" % (y, FEW),
                              "SELECT t.id, %s, n + 1 FROM r JOIN tree AS t ON t.id = r.k + 1 WHERE %s" % (y, FEW),
                              "SELECT up, %s, r.n + 1 FROM tree t JOIN r ON r.k = t.id WHERE t.up IS NOT NULL AND %s" % (y, FEW),
                              "SELECT k, upper(p), n + 1 FROM r WHERE %s" % FEW, "SELECT k + 1, p, n FROM r WHERE k < 9",
                              "SELECT t.id, r.p, r.n + 1 FROM r LEFT JOIN tree t ON t.up = r.k AND t.name <> 'A' WHERE %s" % FEW]))
    return first, step


def edges(r):
    first = [r.choice(["SELECT 0, a, 0 FROM edge", "SELECT 0, 'a', 0", "SELECT DISTINCT 0, a, 0 FROM edge", "SELECT w, b, 0 FROM edge WHERE a = 'a'", "VALUES (0, 'A', 0)", "SELECT 0, upper(a), 0 FROM edge WHERE w > 1"])]
    step = [r.choice(["SELECT 0, e.b, 0 FROM edge e JOIN r ON e.a = r.p", "SELECT e.w, e.b, r.n + 1 FROM edge e JOIN r ON e.a = r.p WHERE %s" % FEW, "SELECT 0, e.b, 0 FROM r, edge e WHERE r.p = e.a",
                      "SELECT k, b, 0 FROM edge e, r WHERE p IN (a, b)", "SELECT 0, CASE WHEN e.a = r.p THEN e.b ELSE e.a END, 0 FROM edge e JOIN r ON r.p = e.a OR r.p = e.b",
                      "SELECT 0, b, 0 FROM r JOIN edge ON a = p EXCEPT SELECT 0, 'a', 0"])]
    return first, step


def with_(r):
    first, step = (tree if r.random() < 0.6 else edges)(r)
    ends = "WHERE" in step[0] and all("n + 1" in s or "k < 9" in s for s in step)
    op = r.choice(["UNION ALL", "UNION"]) if ends else "UNION"
    tail = ""
    if r.random() < 0.4:
        term = lambda: r.choice(["1", "2", "3", "k", "p", "name", "id", "n", "2 COLLATE NOCASE", "2 COLLATE BINARY", "p COLLATE RTRIM", "4"]) + r.choice(["", " DESC", " ASC"]) + r.choice(["", "", "", " NULLS LAST", " NULLS FIRST"])
        tail += " ORDER BY " + ", ".join(term() for _ in range(r.choice([1, 2, 2, 3])))
    if r.random() < 0.3 or (op == "UNION ALL" and not ends):
        tail += " LIMIT %d" % r.randrange(0, 12) + r.choice(["", "", " OFFSET 2"])
    if len(step) > 1 and "LIMIT" not in tail:
        tail += " LIMIT 60"
    body = "%s %s %s%s" % (r.choice([" UNION ALL ", " UNION "]).join(first), op, (" %s " % op).join(step), tail)
    return "WITH RECURSIVE r(k, p, n) AS %s(%s) " % (r.choice(["", "", "", "MATERIALIZED ", "NOT MATERIALIZED "]), body)


def query(r):
    w = with_(r)
    # (SQLite counts a column that ORDER BY names as read by the steps before the one that has it: other ties)
    loose = re.search(r"ORDER BY .*\b(name|id)\b", w) is not None and w.count("SELECT") > 2
    if r.random() < 0.6:
        return w + r.choice(["SELECT * FROM r", "SELECT typeof(k), k, p, n FROM r", "SELECT p, k FROM r LIMIT 5", "SELECT * FROM r WHERE p = 'A'", "SELECT * FROM r WHERE k > 2", "SELECT * FROM r WHERE n = 1 LIMIT 3",
                             "SELECT * FROM r LIMIT 4 OFFSET 3", "SELECT k FROM r WHERE p LIKE 'a%'"]), not loose
    return w + r.choice(["SELECT count(*), sum(k), max(p), min(p) FROM r", "SELECT p, count(*) FROM r GROUP BY p", "SELECT DISTINCT p FROM r", "SELECT * FROM r ORDER BY p, k, n", "SELECT x.k, y.k FROM r x JOIN r y ON x.p = y.p",
                         "SELECT t.id, (SELECT count(*) FROM r WHERE r.k = t.id) FROM tree t", "SELECT id FROM tree WHERE name IN (SELECT p FROM r)", "SELECT id, EXISTS (SELECT 1 FROM r WHERE p = name) FROM tree",
                         "SELECT p FROM r UNION SELECT name FROM tree", "SELECT group_concat(p, '/') FROM (SELECT * FROM r ORDER BY k, p, n)", "SELECT n, row_number() OVER (PARTITION BY n ORDER BY k, p) FROM r",
                         "SELECT t.name, r.n FROM tree t LEFT JOIN r ON r.k = t.id AND r.n > 0"]), False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--queries", type=int, default=800)
    args = ap.parse_args()
    bad = versions = 0
    for rnd in range(args.rounds):
        r = random.Random("%d/%d" % (args.seed, rnd))
        made = tables(r)
        qs = [query(r) for _ in range(args.queries)]
        texts = made + [q for q, _ in qs]
        out = subprocess.run([args.bin, "--json"], input=";\n".join(texts) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(texts):
            print("PROBLEM: %d answers for %d statements" % (len(out), len(texts)))
            return 1
        shown = 0
        for (q, ordered), line, (new, old) in list(zip([("", 0)] * len(made) + qs, out, both(texts)))[len(made):]:
            m = json.loads(line)
            new, old = [None if isinstance(x, str) else [json.dumps(list(row)) for row in x] for x in (new, old)]
            got = [json.dumps(row) for row in m["rows"]] if m["ok"] else None
            see = lambda rows: rows if rows is None or ordered else sorted(rows)
            if see(new) == see(got):
                continue
            if see(new) != see(old):
                versions += 1
                continue
            bad += 1
            shown += 1
            if shown <= 5:
                print(q, "\n  minidb", str(m["rows"] if m["ok"] else m["error"]["message"])[:500], "\n  sqlite", str(new).replace("'", "")[:500])
        if shown:
            print("\n".join(made))
    print("%d queries, %d differ (%d where the versions of SQLite part)" % (args.rounds * args.queries, bad, versions))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
