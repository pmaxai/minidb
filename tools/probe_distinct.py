#!/usr/bin/env python3
"""SELECT DISTINCT over one to three tables, of which one is large, against
Python's sqlite3: with keys of all kinds in the result, or found by it, so that
no two rows can be alike (src/alike.c) or only look as if they could not (keys
that may be NULL, collations, texts equal as numbers, LEFT, RIGHT and FULL
joins); with ORDER BY of the whole result and LIMIT, where few rows are read.

usage: tools/probe_distinct.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
JOINS = [("a", "a"), ("b", "b"), ("a JOIN b ON b.id = a.b", "ab"), ("a LEFT JOIN b ON b.id = a.b", "ab"), ("a LEFT JOIN b ON b.a = a.id", "ab"),
         ("b JOIN a ON a.id = b.a", "ab"), ("b LEFT JOIN a ON a.id = b.a", "ab"), ("a JOIN b ON b.a = a.id", "ab"), ("a JOIN b ON a.b = b.id COLLATE NOCASE", "ab"),
         ("a JOIN b ON a.s = b.id", "ab"), ("a JOIN b ON b.s = a.s AND b.id = a.x", "ab"), ("a RIGHT JOIN b ON b.id = a.b", "ab"), ("a FULL JOIN b ON b.id = a.b", "ab"),
         ("a JOIN b ON b.id = a.b JOIN c ON c.id = b.c", "abc"), ("a JOIN c ON c.id = a.c LEFT JOIN b ON b.c = c.id AND b.n = a.x", "abc"),
         ("a LEFT JOIN b ON b.id = a.b LEFT JOIN c ON c.id = b.c", "abc"), ("b JOIN c ON c.k = b.n AND c.name = 'n3'", "bc")]
RESULTS = ["a.id", "a.b", "a.c", "a.s", "a.x", "a.rowid", "b.id", "b.a", "b.c", "b.s", "b.n", "c.id", "c.k", "c.name", "a.x + 1", "a.s COLLATE BINARY",
           "a.s COLLATE NOCASE", "b.id COLLATE NOCASE", "b.id COLLATE BINARY"]
KEYS = ["a.id", "b.id", "a.b", "b.a", "c.id", "b.c", "b.n"]
WHERE = [("a.x = 3", "a"), ("b.n = 2", "b"), ("b.id = 7", "b"), ("a.id = '9'", "a"), ("a.b = b.a", "ab"), ("b.c = c.id", "bc"), ("c.name = 'n4'", "c"), ("a.x > 5", "a"),
         ("b.s = 'a3'", "b"), ("a.s = 'A2'", "a"), ("c.k IS NULL", "c"), ("b.a IS NOT NULL", "b"), ("a.b IN (SELECT id FROM b WHERE n = 3)", "a"), ("a.id IS 5", "a"),
         ("a.x = 3 OR a.x = 4", "a")]


def tables(r):
    na, nb, nc = r.choice([(5000, 300, 40), (6000, 5000, 50), (300, 5000, 30)])
    ca, cb = r.choice(["", "", "COLLATE NOCASE"]), r.choice(["", "COLLATE NOCASE", "COLLATE RTRIM"])
    ta, tb = r.choice(["INTEGER", "TEXT", "", "REAL", "NUMERIC"]), r.choice(["INTEGER", "TEXT", "", "REAL"])
    ka = r.choice(["INTEGER PRIMARY KEY", "INT PRIMARY KEY", "INT NOT NULL UNIQUE", "INTEGER", "TEXT PRIMARY KEY", "TEXT NOT NULL UNIQUE"])
    kb = r.choice(["INTEGER PRIMARY KEY", "INT PRIMARY KEY", "INT NOT NULL UNIQUE", "TEXT %s NOT NULL UNIQUE" % cb, "TEXT %s UNIQUE" % cb, "UNIQUE", "NOT NULL UNIQUE", "INT"])
    norowid = r.choice(["", " WITHOUT ROWID"]) if "PRIMARY" in kb else ""
    out = ["CREATE TABLE a(id %s, b %s %s, c INT, s TEXT %s, x INT)" % (ka, ta, ca, ca),
           "CREATE TABLE b(id %s, a %s, c INT NOT NULL, s TEXT %s, n INT NOT NULL%s)%s" % (kb, tb, cb, r.choice(["", ", UNIQUE(c, n)"]), norowid),
           "CREATE TABLE c(id INTEGER PRIMARY KEY, k INT, name TEXT NOT NULL, UNIQUE(k, name))"]

    def key(i, kind):
        if r.random() < 0.05 and "NOT NULL" not in kind and "INTEGER" not in kind and not (norowid and kind is kb):
            return "NULL"
        if r.random() < 0.5:
            i = (i + 1) // 2
        if "TEXT" in kind:
            return r.choice(["'0%d'", "'%d'", "'k%d'", "'K%d'", "'%d '"]) % i
        return r.choice(["%d", "'%d'", "%d.0"]) % i if kind.split()[0] in ("UNIQUE", "NOT") else str(i)

    ref = lambda m: r.choice(["%d", "%d", "'%d'", "'k%d'", "'K%d '", "NULL -- %d\n"]) % r.randint(1, m)
    text = lambda: "'%s%d'" % (r.choice(["a", "A", "b ", "b"]), r.randint(0, 9))
    rows = {"a": ["(%s,%s,%d,%s,%d)" % (key(i, ka), ref(nb), r.randint(1, nc), text(), r.randint(0, 9)) for i in range(1, na + 1)],
            "b": ["(%s,%s,%d,%s,%d)" % (key(i, kb), ref(na), (i - 1) % nc + 1, text(), (i - 1) // nc) for i in range(1, nb + 1)],
            "c": ["(%d,%s,'n%d')" % (i, r.randint(1, 5) if r.random() < 0.9 else "NULL", i) for i in range(1, nc + 1)]}
    for t, v in rows.items():
        out += ["INSERT OR IGNORE INTO %s VALUES %s" % (t, ", ".join(v[i:i + 1000])) for i in range(0, len(v), 1000)]
    if r.random() < 0.4:
        out.append("CREATE INDEX i1 ON a(%s)" % r.choice(["b", "c", "x", "s"]))
    if r.random() < 0.4:
        out.append("CREATE INDEX i2 ON b(%s)" % r.choice(["a", "c", "s"]))
    return out


def query(r):
    joined, names = r.choice(JOINS)
    those = lambda l: [x for x in l if x[0] in names]
    cols = r.sample(those(RESULTS), r.randint(1, min(4, len(those(RESULTS))))) if r.random() < 0.5 else r.sample(those(KEYS), r.randint(1, 2))
    where = r.sample([w for w, of in WHERE if set(of) <= set(names)], r.randint(1, 2)) if r.random() < 0.6 else []
    order = r.random() < 0.5
    return "SELECT DISTINCT %s FROM %s%s%s" % (", ".join(cols), joined, " WHERE (%s)" % ") AND (".join(where) if where else "",
                                               " ORDER BY " + ", ".join(cols) + r.choice(["", " LIMIT 7", " LIMIT 5 OFFSET 3", " LIMIT 100"]) if order else ""), order


def alike(v):
    """Which of the texts that are equal under a collation shows is left open."""
    return v.lower().rstrip() if isinstance(v, str) else float(v) if isinstance(v, (int, float)) else v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=40)
    a = ap.parse_args()
    n = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        start, qs = tables(r), [query(r) for _ in range(a.queries)]
        ref = sqlite3.connect(":memory:")
        for s in start:
            ref.execute(s)
        text = ";\n".join(start + [q for q, _ in qs]) + ";\n"
        lines = subprocess.run([a.bin, "--json"], input=text, capture_output=True, text=True).stdout.splitlines()[len(start):]
        for (q, order), line in zip(qs, lines + ["{}"] * (len(qs) - len(lines))):
            n += 1
            got = json.loads(line).get("rows")
            try:
                want = [list(map(alike, x)) for x in ref.execute(q)]
            except sqlite3.Error:
                want = None
            got = None if got is None else [list(map(alike, x)) for x in got]
            if not order and got and want:
                got, want = sorted(got, key=repr), sorted(want, key=repr)
            if got != want:
                bad += 1
                if bad < 6:
                    print("DIFF seed %d: %s\n   %s\n   got  %s\n   want %s" % (seed, q, [s for s in start if "INSERT" not in s], str(got)[:300], str(want)[:300]))
    print("%d queries, %d differ" % (n, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
