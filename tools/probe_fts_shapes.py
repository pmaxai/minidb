#!/usr/bin/env python3
"""Keyword searches as applications write them, against sqlite3: the fts5
table under its name or an alias, joined with the table of its content before
or after it, in IN, EXISTS, scalar and correlated subqueries, WITH and FROM
subqueries, UNION, LEFT JOIN, groups and windows; MATCH by the table's name,
its alias, one column, `=`, f('query'); rank, bm25 with weights, highlight and
snippet as columns, conditions and orders.

  tools/probe_fts_shapes.py [--bin B] [--seed S] [--rounds N] [--queries N] [--file]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

WORDS = ["alpha", "beta", "gamma", "delta", "moon", "sun", "x1", "y2", "stone", "river"]


def text(r, most=8):
    return " ".join(r.choice(WORDS) for _ in range(r.randint(1, most)))


def match(r):
    a, b = r.choice(WORDS), r.choice(WORDS)
    return r.choice([a, a, f"{a} {b}", f"{a} OR {b}", f"{a} NOT {b}", a[:2] + "*", f'"{a} {b}"', f"title : {a}", f"{{title body}} : {a}", f"NEAR({a} {b}, 3)", f"({a} OR {b}) NOT moon"])


class Query:
    """One use of the fts5 table f: how it is called, and what says MATCH."""

    def __init__(self, r, q, alias=None):
        self.r = r
        self.alias = r.choice([None, None, "x", "x"]) if alias is None else alias
        self.n = self.alias or "f"
        self.item = "f" + (r.choice([" ", " AS "]) + self.alias if self.alias else "")
        self.q = q

    def cond(self):
        r = self.r
        forms = [f"f MATCH {self.q}", f"f MATCH {self.q}", f"{self.n}.f MATCH {self.q}", f"f = {self.q}", f"{self.n}.title MATCH {self.q}"]
        if ":" in self.q or "{" in self.q or "qs." in self.q:
            forms = forms[:4]
        return r.choice(forms)

    def value(self):
        r = self.r
        return r.choice(["round(%s, 9)" % self.score(), f"{self.n}.title", f"{self.n}.rowid", "highlight(f, 0, '<', '>')", "snippet(f, -1, '[', ']', '..', 4)", "length(%s.body)" % self.n])

    def score(self):
        return self.r.choice([f"{self.n}.rank", "rank", "bm25(f)", "bm25(f, 5.0, 1.0)", "bm25(f, 0.5)"])


def limit(r):
    return r.choice(["", " LIMIT 3", " LIMIT 5", " LIMIT 1", " LIMIT 4 OFFSET 1"])


def shape(r):
    lit = "'%s'" % match(r).replace("'", "''")
    k = r.randint(0, 20)
    f = Query(r, lit)
    s, n = f.score(), f.n
    by = r.choice([f"{s}, {n}.rowid", f"{n}.rowid", f"{s} DESC, {n}.rowid", f"{s}, {n}.title, {n}.rowid DESC", f"-({s}) DESC, {n}.rowid"])
    low = r.choice(["", "", f" AND {n}.rowid > {r.randint(1, 30)}", f" AND {s} < -0.1", f" AND {n}.title LIKE '%a%'", f" AND rank MATCH 'bm25(3.0, 1.0)'",
                    f" AND {n}.rowid IN (SELECT id FROM docs WHERE cat = {r.randint(0, 4)})", f" AND {n}.rowid {r.choice(['', 'NOT '])}IN (3, 9, 20, 41, 5, 700)",
                    f" AND {n}.rowid BETWEEN {r.randint(1, 50)} AND {r.choice([20, 60, 2000])}", f" AND {n}.rowid <= {r.choice([3, 30, 1500])} AND {n}.title <> ''"])
    if k == 0:
        return f"SELECT {n}.rowid, {f.value()} FROM {f.item} WHERE {f.cond()}{low} ORDER BY {by}{limit(r)}"
    if k in (1, 2):
        j = r.choice([f"{f.item} JOIN docs d ON d.id = {n}.rowid", f"docs d JOIN {f.item} ON {n}.rowid = d.id", f"docs AS d, {f.item}"])
        on = f" AND d.id = {n}.rowid" if "," in j else ""
        if r.random() < 0.2:  # (the order of the rows is the plan's)
            return f"SELECT d.id, d.cat FROM {j} WHERE {f.cond()}{on}{r.choice(['', ' AND d.cat < 3'])}"
        return f"SELECT d.id, d.cat, {f.value()} FROM {j} WHERE {f.cond()}{on}{low}{r.choice(['', ' AND d.cat < 3', ' AND d.n % 2 = 0'])} ORDER BY {by}{limit(r)}"
    if k == 3:
        return f"SELECT id, cat FROM docs WHERE {r.choice(['', 'cat <> 2 AND '])}id {r.choice(['IN', 'IN', 'NOT IN'])} (SELECT rowid FROM {f.item} WHERE {f.cond()} ORDER BY {by}{limit(r)}) ORDER BY id"
    if k == 4:
        return f"WITH hits AS (SELECT {n}.rowid AS id, {s} AS r FROM {f.item} WHERE {f.cond()} ORDER BY {by}{limit(r)}) SELECT d.id, round(h.r, 9), d.title FROM hits h JOIN docs d ON d.id = h.id ORDER BY h.r, d.id{limit(r)}"
    if k == 5:
        return f"SELECT id, r FROM (SELECT {n}.rowid AS id, round({s}, 9) AS r FROM {f.item} WHERE {f.cond()}) WHERE r < {r.choice(['0', '-0.5', '(SELECT avg(r) FROM (SELECT rank AS r FROM f WHERE f MATCH ' + lit + '))'])} ORDER BY r, id{limit(r)}"
    if k in (6, 7):
        c = Query(r, "qs.q")
        what = r.choice([f"{c.n}.rowid", f"round({c.score()}, 9)", "highlight(f, 1, '<', '>')", "snippet(f, 1, '[', ']', '..', 3)"])
        return f"SELECT qs.id, (SELECT {what} FROM {c.item} WHERE {c.cond()} ORDER BY {c.score()}, {c.n}.rowid LIMIT 1) FROM qs ORDER BY 1"
    if k == 8:
        c = Query(r, "qs.q")
        return f"SELECT qs.id FROM qs WHERE {r.choice(['EXISTS', 'NOT EXISTS'])} (SELECT 1 FROM {c.item} WHERE {c.cond()} AND {c.score()} < {r.choice(['0', '-1.2'])}) ORDER BY 1"
    if k == 9:
        c = Query(r, "qs.q")
        what = r.choice([f"{c.n}.rowid", f"{c.n}.rowid", f"round({c.score()}, 9)", f"{c.n}.title", "highlight(f, 1, '<', '>')"])
        j = r.choice([f"qs JOIN {c.item} ON {c.cond()}", f"{c.item} JOIN qs ON {c.cond()}", f"qs LEFT JOIN {c.item} ON {c.cond()}", f"qs, {c.item} WHERE {c.cond()}",
                      f"qs JOIN {c.item} ON {c.cond()} JOIN docs d ON d.id = {c.n}.rowid", f"docs d JOIN {c.item} ON {c.n}.rowid = d.id JOIN qs ON {c.cond()}"])
        return f"SELECT qs.id, {what} FROM {j}{r.choice(['', ' ORDER BY 1, 2' + limit(r), f' ORDER BY {c.score()}, 1, 2' + limit(r)])}"
    if k == 10:
        return f"SELECT qs.id, count({r.choice(['*', '*', 'f.title', 'DISTINCT f.title'])}){r.choice(['', ', round(min(f.rank), 9)', ', max(f.rowid)'])} FROM qs, f(qs.q) GROUP BY qs.id{r.choice(['', ' ORDER BY 1', ' ORDER BY 2 DESC, 1'])}"
    if k == 11:
        g = Query(r, "'%s'" % match(r))
        return f"SELECT {n}.rowid AS id FROM {f.item} WHERE {f.cond()} {r.choice(['UNION', 'UNION ALL', 'INTERSECT', 'EXCEPT'])} SELECT {g.n}.rowid FROM {g.item} WHERE {g.cond()} ORDER BY 1{limit(r)}"
    if k == 12:
        return f"SELECT d.id, x.rowid, round(x.rank, 9) FROM docs d LEFT JOIN f x ON x.rowid = d.id AND x.f MATCH {lit} WHERE d.id < 20 ORDER BY d.id"
    if k == 13:
        return f"SELECT d.cat, count(*), round(min({s}), 9), max(d.id) FROM {f.item} JOIN docs d ON d.id = {n}.rowid WHERE {f.cond()} GROUP BY d.cat ORDER BY {r.choice(['2 DESC, 1', '3, 1', '1'])}{limit(r)}"
    if k == 14:
        return f"SELECT {n}.rowid, row_number() OVER (ORDER BY {s}, {n}.rowid) AS rn FROM {f.item} WHERE {f.cond()} ORDER BY rn{limit(r)}"
    if k == 15:  # reciprocal rank fusion of two orders
        return (f"WITH kw AS (SELECT {n}.rowid AS id, row_number() OVER (ORDER BY {s}, {n}.rowid) AS rn FROM {f.item} WHERE {f.cond()} LIMIT 10), "
                "nn AS (SELECT id, row_number() OVER (ORDER BY abs(n - 40), id) AS rn FROM docs ORDER BY abs(n - 40), id LIMIT 10) "
                "SELECT id, round(sum(1.0 / (60 + rn)), 9) AS s FROM (SELECT id, rn FROM kw UNION ALL SELECT id, rn FROM nn) GROUP BY id ORDER BY s DESC, id LIMIT 8")
    if k == 16:
        return f"SELECT count(*), round(max({s}), 9), sum({n}.rowid) FROM {f.item} WHERE {f.cond()}{low}"
    if k > 17:  # (a query per row of qs: joins, groups, the text from the row or the same for all)
        c = Query(r, "qs.q" if r.random() < 0.7 else lit)
        cn, cs = c.n, c.score()
        frm = r.choice([f"{c.item} JOIN docs d ON d.id = {cn}.rowid", f"docs d JOIN {c.item} ON {cn}.rowid = d.id", f"docs d JOIN {c.item} ON {cn}.rowid = d.id JOIN docs e ON e.id = d.n"])
        w = f"{c.cond()}{r.choice(['', ' AND d.cat <> qs.id % 5', ' AND d.cat < 3', f' AND d.n > qs.id', f' AND {cn}.rowid > qs.id * 5', f' AND {cs} < -0.2'])}"
        what = r.choice(["d.id", f"round({cs}, 9)", "d.title", "highlight(f, 1, '<', '>')", f"d.cat || ' ' || {cn}.title"])
        inner = r.choice([f"SELECT {what} FROM {frm} WHERE {w} ORDER BY {cs}, d.id LIMIT 1{r.choice(['', '', ' OFFSET 1'])}",
                          f"SELECT count(*) || ' ' || coalesce(sum(d.n), '-') FROM {frm} WHERE {w}",
                          f"SELECT round({r.choice(['min', 'max', 'avg'])}({cs}), 9) FROM {frm} WHERE {w}",
                          f"SELECT group_concat(id) FROM (SELECT d.id FROM {frm} WHERE {w} ORDER BY {cs}, d.id LIMIT 4)",
                          f"SELECT max(n) FROM (SELECT d.cat, count(*) AS n FROM {frm} WHERE {w} GROUP BY d.cat)",
                          f"SELECT d.cat FROM {frm} WHERE {w} GROUP BY d.cat ORDER BY min({cs}), 1 LIMIT 1",
                          f"SELECT count(*) FROM (SELECT DISTINCT d.cat, d.n % 3 FROM {frm} WHERE {w})",
                          f"SELECT id FROM (SELECT d.id AS id, row_number() OVER (ORDER BY {cs}, d.id) AS rn FROM {frm} WHERE {w}) WHERE rn = 2",
                          f"SELECT count(*) FROM (SELECT d.id FROM {frm} WHERE {w} {r.choice(['UNION', 'EXCEPT', 'INTERSECT', 'UNION ALL'])} SELECT rowid FROM f WHERE f MATCH qs.q AND rowid < 50)",
                          f"SELECT count({cn}.rowid) FROM docs d LEFT JOIN {c.item} ON {cn}.rowid = d.id AND {c.cond()} WHERE d.cat = qs.id % 5"])
        if r.random() < 0.25:
            return f"SELECT qs.id FROM qs WHERE {r.choice(['EXISTS', 'NOT EXISTS'])} (SELECT 1 FROM {frm} WHERE {w}) ORDER BY 1"
        if r.random() < 0.15:
            return f"SELECT qs.id FROM qs WHERE qs.id {r.choice(['IN', 'NOT IN'])} (SELECT d.{r.choice(['id', 'n', 'cat'])} FROM {frm} WHERE {w}) ORDER BY 1"
        return f"SELECT qs.id, ({inner}) FROM qs ORDER BY 1"
    a, b = Query(r, lit, "x"), Query(r, "'%s'" % match(r), "y")
    return f"SELECT x.rowid, y.rowid FROM f x JOIN f y ON y.rowid = x.rowid + 1 WHERE x.f MATCH {a.q} AND y.f MATCH {b.q} ORDER BY 1, 2{limit(r)}"


def same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) < 1e-8
    return a == b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--queries", type=int, default=100)
    ap.add_argument("--why", action="store_true", help="count what fails in sqlite3")
    ap.add_argument("--file", action="store_true", help="the queries in another process than the tables")
    a = ap.parse_args()
    asked = failed = differ = 0
    why = {}
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        rows = r.choice([5, 40, 300, 2500])
        kind = r.choice(["", ", content='docs', content_rowid='id'", ", content='docs', content_rowid='id'"])
        s = ["CREATE TABLE docs(id INTEGER PRIMARY KEY, title TEXT, body TEXT, cat INT, n INT);",
             "INSERT INTO docs VALUES " + ", ".join("(%d, '%s', '%s', %d, %d)" % (i, text(r, 4), text(r, 20), r.randint(0, 4), r.randint(0, 99)) for i in range(1, rows + 1)) + ";",
             f"CREATE VIRTUAL TABLE f USING fts5(title, body{kind});", "INSERT INTO f(rowid, title, body) SELECT id, title, body FROM docs;",
             "CREATE TABLE qs(id INTEGER PRIMARY KEY, q TEXT);",
             "INSERT INTO qs(q) VALUES " + ", ".join("('%s')" % match(r) for _ in range(6)) + ";"]
        if r.random() < 0.3:
            s.append("INSERT INTO f(f, rank) VALUES ('rank', 'bm25(4.0, 0.5)');")
        q = [shape(r) + ";" for _ in range(a.queries)]
        db = sqlite3.connect(":memory:")
        for x in s:
            db.execute(x)
        with tempfile.TemporaryDirectory() as d:
            path = [os.path.join(d, "f.db")] if a.file else []
            run = lambda sql: subprocess.run([a.bin, "--json"] + path, input="\n".join(sql) + "\n", capture_output=True, text=True)
            p = run(s if a.file else s + q)
            if a.file:
                p = run(q)
        out = p.stdout.splitlines()[0 if a.file else len(s):]
        if len(out) != len(q):
            print("seed %d: %d answers for %d queries\n%s" % (seed, len(out), len(q), p.stderr[:1500]))
            differ += 1
        for x, line in zip(q, out):
            asked += 1
            got = json.loads(line)
            try:
                want = [list(w) for w in db.execute(x)]
            except sqlite3.Error as e:
                failed += 1
                why[str(e)[:60]] = why.get(str(e)[:60], 0) + 1
                want = str(e)
                if not got["ok"]:
                    continue
            g = got.get("rows")
            if isinstance(want, list) and g is not None and len(g) == len(want) and all(len(u) == len(v) and all(map(same, u, v)) for u, v in zip(g, want)):
                continue
            if isinstance(want, str) and ("unable to use function" in want or "no query solution" in want or "no such cursor" in want):
                continue  # (SQLite gives up where its plan does not ask the index, or a LEFT JOIN has no row)
            differ += 1
            if differ <= 8:
                print("seed %d: %s\n  minidb %s\n  sqlite %s" % (seed, x, line[:400], str(want)[:400]))
    if a.why:
        print(why)
    print("%d queries, %d fail in sqlite3, %d differ" % (asked, failed, differ))
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
