#!/usr/bin/env python3
"""Random everyday queries over three tables in memory (60,000, 20,000 and
2,000 rows, a random set of indexes), each timed here and in Python's sqlite3,
or in another minidb: prints the ones that are slower (measured again before),
and wrong answers. Finds the plans that nobody thought of.

    tools/speed_fuzz.py [--bin B] [--seed S] [--rounds N] [--queries N] [--ratio R]
                        [--against OTHER_MINIDB] [--least MS] [--file] [--items]

--file: the tables are in a file, which each query opens anew: a process of
its own here (without what a process takes that asks for nothing), a new
connection there. A query is listed if it takes R times as long as there (default 2.5) and MS
milliseconds (default 3). sqlite3 is stopped after 3 seconds a query.
--items: also expressions such as lower(s), with indexes on them and partial ones."""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NA, NB, NC = 60000, 20000, 2000
INDEXES = ["a(bid)", "a(k)", "a(s)", "a(t, d)", "a(x)", "a(d)", "a(k, x)", "a(n)", "b(cid)", "b(name)", "b(q, w)", "c(label)", "c(z)"]


ITEMS = ["a(lower(s))", "a(k * 2)", "a(coalesce(n, 0))", "a(substr(d, 1, 7))", "a(x) WHERE t = 'open'", "a(d) WHERE n IS NOT NULL", "a(substr(d, 1, 7), k)", "b(lower(name))", "b(name COLLATE NOCASE)", "b(q + cid)", "b(w) WHERE q > 7"]


def setup(seed, items=False):
    q = random.Random(5)
    out = ["CREATE TABLE a(id INTEGER PRIMARY KEY, bid INTEGER, k INTEGER, s TEXT, t TEXT, x REAL, d TEXT, n INTEGER)",
           "CREATE TABLE b(id INTEGER PRIMARY KEY, cid INTEGER, name TEXT, q INTEGER, w REAL)",
           "CREATE TABLE c(id INTEGER PRIMARY KEY, label TEXT, z INTEGER)"]
    rows = {"a": ["(%d,%d,%d,'s%d','%s',%.2f,'2024-%02d-%02d',%s)" % (i, q.randint(1, NB), q.randint(0, 99), q.randint(0, 5000), q.choice(["open", "done", "new", "old"]),
                                                                    q.uniform(0, 1000), q.randint(1, 12), q.randint(1, 28), q.choice(["NULL", q.randint(0, 10**6)])) for i in range(1, NA + 1)],
            "b": ["(%d,%d,'name %d',%d,%.3f)" % (i, q.randint(1, NC), q.randint(0, NB), q.randint(0, 9), q.uniform(0, 10)) for i in range(1, NB + 1)],
            "c": ["(%d,'label %d',%d)" % (i, i % 50, i % 7) for i in range(1, NC + 1)]}
    for t, v in rows.items():
        out += ["INSERT INTO %s VALUES %s" % (t, ",".join(v[i:i + 1000])) for i in range(0, len(v), 1000)]
    r = random.Random(seed)
    return out + ["CREATE INDEX i%d ON %s" % (i, x) for i, x in enumerate(r.sample(INDEXES + (ITEMS if items else []), r.randint(0, 8)))]


class Queries:
    def __init__(self, seed, items=False):
        r = self.r = random.Random(seed)
        self.values = {
            "a.id": lambda: str(r.randint(1, NA)), "a.bid": lambda: str(r.randint(1, NB)), "a.k": lambda: str(r.randint(0, 99)), "a.s": lambda: "'s%d'" % r.randint(0, 5000),
            "a.t": lambda: r.choice(["'open'", "'done'", "'new'"]), "a.x": lambda: "%.1f" % r.uniform(0, 1000), "a.d": lambda: "'2024-%02d-%02d'" % (r.randint(1, 12), r.randint(1, 28)),
            "a.n": lambda: str(r.randint(0, 10**6)), "b.id": lambda: str(r.randint(1, NB)), "b.cid": lambda: str(r.randint(1, NC)), "b.name": lambda: "'name %d'" % r.randint(0, NB),
            "b.q": lambda: str(r.randint(0, 9)), "b.w": lambda: "%.2f" % r.uniform(0, 10), "c.id": lambda: str(r.randint(1, NC)), "c.label": lambda: "'label %d'" % r.randint(0, 49),
            "c.z": lambda: str(r.randint(0, 6))}
        if items:
            self.values.update({"lower(a.s)": self.values["a.s"], "a.k * 2": lambda: str(r.randint(0, 198)), "coalesce(a.n, 0)": self.values["a.n"], "substr(a.d, 1, 7)": lambda: "'2024-%02d'" % r.randint(1, 12),
                                "lower(b.name)": self.values["b.name"], "b.name COLLATE NOCASE": self.values["b.name"], "b.q + b.cid": lambda: str(r.randint(0, NC))})

    def cols(self, tables):
        return [c for c in self.values if (c[0] if c[1] == "." else c[c.index(".") - 1]) in tables]

    def cond(self, tables, depth=0):
        r = self.r
        k, c = r.random(), r.choice(self.cols(tables))
        v = self.values[c]
        if depth < 2 and k < 0.15:
            return "(%s %s %s)" % (self.cond(tables, depth + 1), r.choice(["AND", "AND", "OR"]), self.cond(tables, depth + 1))
        if k < 0.45:
            return "%s = %s" % (c, v())
        if k < 0.6:
            return "%s %s %s" % (c, r.choice(["<", ">", "<=", ">="]), v())
        if k < 0.68:
            return "%s BETWEEN %s AND %s" % (c, v(), v())
        if k < 0.75:
            return "%s IN (%s)" % (c, ", ".join(v() for _ in range(r.randint(2, 5))))
        if k < 0.8:
            texts = [x for x in self.cols(tables) if x in ("a.s", "a.t", "b.name", "c.label", "a.d")] or ["1"]
            return "%s LIKE '%s'" % (r.choice(texts), r.choice(["s1%", "%5", "%0%", "label 1%", "2024-0%"]))
        if k < 0.84:
            return "%s IS %sNULL" % (c, r.choice(["", "NOT "]))
        if k < 0.9 and "a" in tables:
            return "a.bid %sIN (SELECT b.id FROM b WHERE %s)" % (r.choice(["", "NOT "]), self.cond("b", 2))
        if k < 0.95 and "b" in tables:
            return "%sEXISTS (SELECT 1 FROM a WHERE a.bid = b.id AND %s)" % (r.choice(["", "NOT "]), self.cond("a", 2)) if "a" not in tables else \
                "b.cid IN (SELECT c.id FROM c WHERE %s)" % self.cond("c", 2)
        return "%s <> %s" % (c, v())

    def tables(self):
        r = self.r
        k, left = r.random(), r.choice(["", "", "LEFT "])
        if k < 0.45:
            t = r.choice("aaab")
            return t, t
        if k < 0.75:
            return "ab", "a %sJOIN b ON b.id = a.bid" % left
        if k < 0.85:
            return "bc", "b %sJOIN c ON c.id = b.cid" % left
        if k < 0.93:
            return "ab", "b %sJOIN a ON a.bid = b.id" % left
        return "abc", "a JOIN b ON b.id = a.bid JOIN c ON c.id = b.cid"

    def agg(self, tables):
        c = self.r.choice(self.cols(tables))
        return self.r.choice(["count(*)", "count(%s)" % c, "min(%s)" % c, "max(%s)" % c, "sum(%s)" % c, "avg(%s)" % c, "count(DISTINCT %s)" % c])

    def query(self):
        r = self.r
        ts, joined = self.tables()
        where = " WHERE " + " AND ".join(self.cond(ts) for _ in range(r.randint(1, 3))) if r.random() < 0.8 else ""
        k, main, limit = r.random(), ts[0], r.choice([" LIMIT 10", " LIMIT 20 OFFSET 40", " LIMIT 100", ""])
        if k < 0.3:
            d = r.choice([" DESC", ""])
            return "SELECT %s FROM %s%s ORDER BY %s%s, %s%s" % (", ".join(r.sample(self.cols(ts), r.randint(1, 3))), joined, where, r.choice(self.cols(ts)), d,
                                                               ", ".join(t + ".id" + d for t in ts), limit or " LIMIT 500")
        if k < 0.45:
            return "SELECT %s, %s FROM %s%s" % (self.agg(ts), self.agg(ts), joined, where)
        if k < 0.7:
            by = ", ".join(r.sample([c for c in self.cols(ts) if not c.endswith(".id")], r.randint(1, 2)))
            having = r.choice(["", "", " HAVING count(*) > %d" % r.randint(1, 5)])
            return "SELECT %s, %s, %s FROM %s%s GROUP BY %s%s ORDER BY %s%s%s" % (by, self.agg(ts), self.agg(ts), joined, where, by, having,
                                                                                 r.choice(["", "2 DESC, ", "count(*) DESC, "]), by, r.choice([" LIMIT 10", " LIMIT 10", ""]))
        if k < 0.78:
            c = ", ".join(r.sample(self.cols(ts), r.randint(1, 2)))
            return "SELECT DISTINCT %s FROM %s%s ORDER BY %s%s" % (c, joined, where, c, limit or " LIMIT 50")
        if k < 0.86:
            c, p = r.choice(self.cols(main)), r.choice([x for x in self.cols(main) if not x.endswith(".id")])
            own = " WHERE " + self.cond(main) if r.random() < 0.8 else ""
            fn = r.choice(["row_number()", "sum(%s)" % c, "lag(%s)" % c, "rank()", "max(%s)" % c])
            return "SELECT * FROM (SELECT %s.id AS i, %s OVER (PARTITION BY %s ORDER BY %s, %s.id) AS v FROM %s%s) WHERE %s ORDER BY i LIMIT 200" % (
                main, fn, p, c, main, main, own, r.choice(["v <= 3", "i < 500", "v IS NOT NULL"]))
        if k < 0.93:
            return "SELECT b.id, b.name, (SELECT %s FROM a WHERE a.bid = b.id%s) AS v FROM b WHERE %s ORDER BY %sb.id LIMIT 20" % (
                self.agg("a"), r.choice(["", " AND " + self.cond("a", 2)]), self.cond("b", 2), r.choice(["v DESC, ", ""]))
        if k < 0.97:
            return "WITH g AS (SELECT a.bid AS bid, count(*) AS n, max(a.x) AS m FROM a WHERE %s GROUP BY a.bid) SELECT b.name, g.n, g.m FROM g JOIN b ON b.id = g.bid " \
                   "WHERE %s ORDER BY g.n DESC, b.id LIMIT 10" % (self.cond("a"), self.cond("b"))
        return "SELECT x FROM (SELECT a.x AS x FROM a WHERE %s %s SELECT b.w FROM b WHERE %s) ORDER BY x LIMIT 20" % (
            self.cond("a"), r.choice(["UNION", "UNION ALL", "EXCEPT", "INTERSECT"]), self.cond("b"))


class Minidb:
    def __init__(self, binary):
        self.p = subprocess.Popen([binary, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def load(self, stmts):
        for s in stmts:
            self.ask(s)

    def ask(self, q):
        t = time.time()
        self.p.stdin.write(q + ";\n")
        self.p.stdin.flush()
        line = self.p.stdout.readline()
        return time.time() - t, json.loads(line).get("rows")


class MinidbFile:
    """Each query a process."""

    def __init__(self, binary, folder):
        self.args, self.idle = [binary, "--json", os.path.join(folder, os.path.basename(binary) + ".mdb")], 0

    def load(self, stmts):
        subprocess.run(self.args, input=";\n".join(stmts) + ";\n", stdout=subprocess.DEVNULL, text=True)
        self.idle = min(self.ask("SELECT 1")[0] for _ in range(20))

    def ask(self, q):
        t = time.time()
        out = subprocess.run(self.args, input=q + ";\n", capture_output=True, text=True).stdout
        return max(time.time() - t - self.idle, 1e-6), json.loads(out).get("rows")


class SqliteFile:
    """Each query a connection."""

    def __init__(self, folder):
        self.path = os.path.join(folder, "x.sqlite")

    def load(self, stmts):
        d = sqlite3.connect(self.path, isolation_level=None)
        d.execute("BEGIN")
        for s in stmts:
            d.execute(s)
        d.execute("COMMIT")
        d.close()

    def ask(self, q):
        s = Sqlite(self.path)
        x = s.ask(q)
        s.d.close()
        return x


class Sqlite:
    def __init__(self, path=":memory:"):
        self.d, self.stop = sqlite3.connect(path), 0
        self.d.set_progress_handler(lambda: time.time() > self.stop, 10000)

    def load(self, stmts):
        self.stop = time.time() + 600
        for s in stmts:
            self.d.execute(s)

    def ask(self, q):
        t = time.time()
        self.stop = t + 3
        try:
            rows = [list(v) for v in self.d.execute(q)]
        except sqlite3.OperationalError:
            rows = None
        return time.time() - t, rows


def close(a, b):
    num = isinstance(a, (int, float)) and isinstance(b, (int, float))
    return a == b or (num and abs(a - b) <= 1e-9 * max(1, abs(b)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--against")
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--items", action="store_true")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=1)
    ap.add_argument("--queries", type=int, default=250)
    ap.add_argument("--ratio", type=float, default=2.5)
    ap.add_argument("--least", type=float, default=3)
    a = ap.parse_args()
    folder = tempfile.TemporaryDirectory()
    for seed in range(a.seed, a.seed + a.rounds):
        if a.file:
            own = [tempfile.mkdtemp(dir=folder.name) for _ in range(2)]
            ours, other = MinidbFile(a.bin, own[0]), MinidbFile(a.against, own[1]) if a.against else SqliteFile(own[1])
        else:
            ours, other = Minidb(a.bin), Minidb(a.against) if a.against else Sqlite()
        ours.load(setup(seed, a.items))
        other.load(setup(seed, a.items))
        qs, total, slower, wrong = Queries(seed, a.items), [0, 0], 0, 0
        for _ in range(a.queries):
            q = qs.query()
            (y, got), (x, want) = ours.ask(q), other.ask(q)
            total[0] += y
            total[1] += x
            if want is not None and (got is None or len(got) != len(want) or not all(all(map(close, g, w)) for g, w in zip(got, want))):
                wrong += 1
                print("DIFFERENT %s\n   got  %s\n   want %s" % (q, str(got)[:200], str(want)[:200]))
            slow = lambda: y * 1000 > a.least and y > a.ratio * x
            for _ in range(3):
                if slow() and want is not None:
                    y, x = min(y, ours.ask(q)[0]), max(min(x, other.ask(q)[0]), 1e-6)
            if slow():
                slower += 1
                print("%7.1f ms, there %7.1f: %s" % (y * 1000, x * 1000, q))
        print("seed %d: %d queries in %.2f s, there %.2f s; %d slower, %d different" % (seed, a.queries, *total, slower, wrong))


if __name__ == "__main__":
    main()
