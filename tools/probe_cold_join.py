#!/usr/bin/env python3
"""Joins that need few rows of tables that stay in the file, one process per
statement: ORDER BY … LIMIT by one of the tables (its first rows lead, the
others are looked up), LEFT JOIN, groups, count(*) and other subqueries for
each row, counts by an index alone. The tables change now and then, so
that some rows are newer than the stored indexes. Compared with sqlite3.
With --memory the same in one process and without a file (lead.c).

usage: tools/probe_cold_join.py [--bin ./minidb] [--rounds 8] [--seed 1] [--memory]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SCHEMA = ["CREATE TABLE u(id INTEGER PRIMARY KEY, name TEXT, team INT, score REAL)",
          "CREATE TABLE p(id INTEGER PRIMARY KEY, uid INT, at TEXT, likes INT, kind TEXT)",
          "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INT, uid INT, at TEXT, body TEXT)",
          "CREATE TABLE l(pid INT, tag INT, PRIMARY KEY (pid, tag))"]
INDEXES = ["CREATE INDEX p_uid ON p(uid)", "CREATE INDEX p_at ON p(at)", "CREATE INDEX p_uid_at ON p(uid, at)", "CREATE INDEX p_likes ON p(likes)",
           "CREATE INDEX p_kind ON p(kind, likes)", "CREATE INDEX c_pid ON c(pid)", "CREATE INDEX c_uid ON c(uid, at)", "CREATE INDEX c_at ON c(at DESC)",
           "CREATE INDEX l_tag ON l(tag)", "CREATE INDEX u_team ON u(team)", "CREATE INDEX u_name ON u(name COLLATE NOCASE)", "CREATE INDEX p_big ON p(uid) WHERE likes > 900"]


class Data:
    """The rows' values: some skew, NULLs and references to nothing."""

    def __init__(self, r):
        self.r = r
        self.users, self.posts, self.comments = r.choice([60, 900, 5000]), r.randint(4200, 9000), r.randint(4200, 12000)

    def one(self, n):
        r = self.r
        return "NULL" if r.random() < 0.02 else str(r.randint(1, max(2, n // 50)) if r.random() < 0.3 else r.randint(0, n + 5))

    def at(self):
        r = self.r
        return "NULL" if r.random() < 0.01 else f"'2024-{r.randint(1, 12):02d}-{r.randint(1, 28):02d}'"

    def row(self, t, i):
        r = self.r
        if t == "u":
            return f"({i}, '{r.choice(['Ann', 'bob', 'Cy', 'dee'])}{r.randint(0, 200)}', {r.randint(0, 9)}, {r.randint(0, 40) / 4})"
        if t == "p":
            return f"({i}, {self.one(self.users)}, {self.at()}, {r.randint(0, 1000)}, '{r.choice('abcd')}')"
        return f"({i}, {self.one(self.posts)}, {self.one(self.users)}, {self.at()}, 'text {i}')"

    def setup(self):
        r = self.r
        sql = list(SCHEMA)
        for t, n in ("u", self.users), ("p", self.posts), ("c", self.comments):
            rows = [self.row(t, i) for i in range(1, n + 1)]
            sql += [f"INSERT INTO {t} VALUES " + ", ".join(rows[i:i + 1500]) for i in range(0, n, 1500)]
        pairs = [f"({i}, {x})" for i in range(1, self.posts) for x in r.sample(range(40), r.choice([0, 1, 1, 2, 3]))]
        sql += ["INSERT INTO l VALUES " + ", ".join(pairs[i:i + 1500]) for i in range(0, len(pairs), 1500)]
        return sql + r.sample(INDEXES, r.randint(4, len(INDEXES)))

    def change(self):
        r = self.r
        t = r.choice("upc")
        n = {"u": self.users, "p": self.posts, "c": self.comments}[t]
        i = r.randint(1, n)
        k = r.random()
        if k < 0.35:
            return f"INSERT OR REPLACE INTO {t} VALUES {self.row(t, r.choice([i, n + r.randint(1, 50)]))}"
        if k < 0.5:
            return f"DELETE FROM {t} WHERE id = {i}"
        if k < 0.55: # (rows of all pages: the stored indexes are too old then)
            return f"UPDATE {t} SET {dict(u='team = team + 1', p='likes = likes + 1', c='pid = pid + 1')[t]} WHERE id % {r.choice([23, 61, 200])} = {r.randint(0, 22)}"
        if t == "u":
            return f"UPDATE u SET team = {r.randint(0, 9)}, name = 'Zed{i}' WHERE id = {i}"
        what = r.choice([f"uid = {self.one(self.users)}", f"at = {self.at()}"] + ([f"likes = {r.randint(0, 1100)}"] if t == "p" else [f"pid = {self.one(self.posts)}"]))
        return f"UPDATE {t} SET {what} WHERE id BETWEEN {i} AND {i + r.choice([0, 0, 3, 30])}"


def condition(d, a):
    r = d.r
    if a == "u":
        return r.choice([f"u.team = {r.randint(0, 9)}", f"u.id < {r.randint(1, d.users)}", f"u.name LIKE '{r.choice(['Ann', 'b', 'zed', 'C%1'])}%'", f"u.score > {r.randint(0, 10)}",
                         f"u.name = 'Bob{r.randint(0, 200)}' COLLATE NOCASE", f"u.id = {r.randint(1, d.users)}", "u.id IS NOT NULL"])
    if a == "p":
        return r.choice([f"p.likes > {r.choice([0, 500, 900, 990])}", f"p.uid = {d.one(d.users)}", f"p.kind = '{r.choice('abcd')}'", f"p.at < '2024-{r.randint(1, 12):02d}-10'", f"p.at >= '2024-{r.randint(1, 12):02d}-10'",
                         "p.uid IS NOT NULL", f"p.uid IN ({r.randint(1, 60)}, {r.randint(1, 60)}, {r.randint(1, 60)})", f"p.id > {r.randint(1, d.posts)}", "p.uid IS NULL"])
    if a == "c":
        return r.choice([f"c.uid = {d.one(d.users)}", f"c.pid = {d.one(d.posts)}", f"c.at > '2024-{r.randint(1, 12):02d}-10'", f"c.id <= {r.randint(1, d.comments)}", "c.pid IS NOT NULL",
                         f"c.body LIKE '%{r.randint(1, 99)}'", f"c.body = 'text {r.randint(1, d.comments)}'"])
    return r.choice([f"l.tag = {r.randint(0, 41)}", f"l.tag IN ({r.randint(0, 40)}, {r.randint(0, 40)})", f"l.pid = {r.randint(1, d.posts)}"])


LINKS = {("p", "u"): "p.uid = u.id", ("c", "p"): "c.pid = p.id", ("c", "u"): "c.uid = u.id", ("l", "p"): "l.pid = p.id", ("c", "l"): "c.pid = l.pid"}
ORDERS = {"u": ["u.name", "u.team", "u.score", "u.id"], "p": ["p.at", "p.likes", "p.id", "p.uid", "p.kind"], "c": ["c.at", "c.id", "c.uid", "c.pid"], "l": ["l.tag", "l.pid"]}
KEYS = {"u": ["u.id"], "p": ["p.id"], "c": ["c.id"], "l": ["l.pid", "l.tag"]}


def link(r, a, b):
    s = LINKS.get((a, b)) or LINKS.get((b, a))
    x, y = s.split(" = ")
    return s if r.random() < 0.7 else f"{y} = {x}"


def joined(d):
    """A FROM clause of two or three tables and the names in it."""
    r = d.r
    names = r.choice([["p", "u"], ["u", "p"], ["c", "p"], ["p", "c"], ["c", "p", "u"], ["u", "p", "c"], ["p", "u", "c"], ["l", "p"], ["l", "p", "u"], ["p", "l"], ["c", "u"], ["u", "c"]])
    frm = names[0]
    for i, b in enumerate(names[1:], 1):
        a = next(x for x in names[:i][::-1] if (x, b) in LINKS or (b, x) in LINKS)
        kind = r.choice(["JOIN", "JOIN", "LEFT JOIN"])
        extra = f" AND {condition(d, b)}" if r.random() < 0.2 else ""
        frm += f" {kind} {b} ON {link(r, a, b)}{extra}"
    return frm, names


def order(d, names):
    r = d.r
    lead = r.choice(names)
    terms = [f"{x}{r.choice(['', ' DESC'])}" for x in r.sample(ORDERS[lead], r.choice([1, 1, 2]))]
    if r.random() < 0.2:
        terms.append(r.choice(ORDERS[r.choice(names)]))
    back = r.choice(["", " DESC"])
    return ", ".join(terms + [k + back for a in [lead] + [n for n in names if n != lead] for k in KEYS[a]])


def query(d):
    r = d.r
    part = r.random()
    limit = f" LIMIT {r.choice([1, 5, 10, 10, 20, 100])}" + (f" OFFSET {r.choice([1, 10, 50])}" if r.random() < 0.2 else "")
    if r.random() < 0.12: # (the newest one of each: a subquery is the key)
        a, b = r.choice([("u", "p"), ("p", "c"), ("u", "c")])
        x, y = LINKS[(b, a)].split(" = ")
        pick = r.choice([f"SELECT {r.choice(['max', 'min'])}(x.id) FROM {b} x WHERE {'x' + x[1:]} = {y}", f"SELECT x.id FROM {b} x WHERE {'x' + x[1:]} = {y} ORDER BY x.at DESC, x.id LIMIT 1"])
        where = f" WHERE {condition(d, a)}" if r.random() < 0.5 else ""
        by = r.choice([f"{a}.id", f"{a}.id DESC", f"{r.choice(ORDERS[a])}, {a}.id"])
        return f"SELECT {a}.id, {b}.id, {b}.at FROM {a} {r.choice(['JOIN', 'LEFT JOIN'])} {b} ON {b}.id = ({pick}){where} ORDER BY {by}{r.choice([limit, limit, ''])}"
    if part < 0.5:
        frm, names = joined(d)
        where = [condition(d, r.choice(names)) for _ in range(r.choice([0, 0, 1, 1, 2]))]
        if len(where) == 2 and r.random() < 0.2:
            where = [f"({where[0]} OR {where[1]})"]
        cols = [k for a in names for k in KEYS[a]] + [r.choice(ORDERS[r.choice(names)])]
        if where and r.random() < 0.25: # (all rows, in any order)
            return f"SELECT {', '.join(cols)} FROM {frm} WHERE {' AND '.join(where)}"
        return f"SELECT {', '.join(cols)} FROM {frm}{' WHERE ' if where else ''}{' AND '.join(where)} ORDER BY {order(d, names)}{limit}"
    if part < 0.65:
        a, b = r.choice([("u", "p"), ("p", "c"), ("u", "c"), ("p", "l")])
        sub = r.choice(["count(*)", "count(*)", f"max({ORDERS[b][0]})", f"min({KEYS[b][0]})", f"sum({KEYS[b][0]})"])
        extra = f" AND {condition(d, b)}" if r.random() < 0.3 else ""
        where = f" WHERE {condition(d, a)}" if r.random() < 0.5 else ""
        return f"SELECT {a}.id, (SELECT {sub} FROM {b} WHERE {link(r, a, b)}{extra}) AS n FROM {a}{where} ORDER BY {r.choice(['n DESC, ', '', '', ORDERS[a][0] + ', '])}{a}.id{limit}"
    if part < 0.72:
        t = r.choice("pcul")
        terms = " AND ".join(condition(d, t) for _ in range(r.choice([1, 1, 2])))
        return f"SELECT count(*) FROM {t} WHERE {terms}"
    if part < 0.95:
        a, b = r.choice([("u", "p"), ("p", "c"), ("u", "c")])
        where = f" WHERE {condition(d, a)}" if r.random() < 0.6 else ""
        frm = f"{a} {r.choice(['JOIN', 'LEFT JOIN'])} {b} ON {link(r, a, b)}"
        if a == "u" and b == "p" and r.random() < 0.3:
            frm += f" {r.choice(['JOIN', 'LEFT JOIN'])} c ON c.pid = p.id"
        what = r.choice([f"max({ORDERS[b][0]})", f"sum({KEYS[b][0]})", f"group_concat({KEYS[b][0]})", f"avg({KEYS[b][0]})", ORDERS[a][0], f"count(DISTINCT {ORDERS[b][1]})"])
        by = r.choice([f"{a}.id", f"{a}.id", f"{ORDERS[a][1]}, {a}.id"])
        having = r.choice(["", "", "", " HAVING n > 1", f" HAVING {ORDERS[a][0]} > 'B'"])
        first = r.choice(["n DESC, ", "", "", f"{r.choice(ORDERS[a])}{r.choice(['', ' DESC'])}, "])
        if by == f"{a}.id" and r.random() < 0.2: # (the groups come in the order of their key)
            return f"SELECT {a}.id, count({KEYS[b][0]}) AS n, {what} FROM {frm}{where} GROUP BY {by}{having}{limit}"
        return f"SELECT {a}.id, count({KEYS[b][0]}) AS n, {what} FROM {frm}{where} GROUP BY {by}{having} ORDER BY {first}{a}.id{r.choice(['', ' DESC'])}{limit}"
    a, b = r.choice([("u", "p"), ("p", "c"), ("p", "l")])
    return f"SELECT {a}.id FROM {a} WHERE {r.choice(['', 'NOT '])}EXISTS (SELECT 1 FROM {b} WHERE {link(r, a, b)} AND {condition(d, b)}) ORDER BY {ORDERS[a][0]}, {a}.id{limit}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=8)
    ap.add_argument("--steps", type=int, default=60)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--memory", action="store_true")
    a = ap.parse_args()
    binary = os.path.abspath(a.bin)
    total = bad = other = 0
    for seed in range(a.seed, a.seed + a.rounds):
        d = Data(random.Random(seed))
        lite = sqlite3.connect(":memory:")
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "x.db")
            session = subprocess.Popen([binary, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) if a.memory else None

            def ask(q):
                """The answer to q: of the session, or of a process on the file."""
                if session:
                    session.stdin.write(q + ";\n")
                    session.stdin.flush()
                    line = session.stdout.readline()
                    return json.loads(line).get("rows", line[:300]) if line else f"exit {session.wait()}"
                p = subprocess.run([binary, "--json", path], input=q + ";", text=True, capture_output=True)
                return json.loads(p.stdout).get("rows", p.stdout[:300]) if p.returncode == 0 else f"exit {p.returncode} {p.stderr[-300:]}"

            def run(sql):
                for q in sql:
                    lite.execute(q)
                    if session:
                        ask(q)
                if session:
                    return
                p = subprocess.run([binary, path], input=";\n".join(sql) + ";", text=True, capture_output=True)
                if p.returncode:
                    sys.exit(f"seed {seed}: exit {p.returncode}: {p.stderr[-500:]}")

            run(d.setup())
            for _ in range(a.steps):
                if d.r.random() < 0.15:
                    run([d.change() for _ in range(d.r.choice([1, 5, 40]))])
                q = query(d)
                want = [list(x) for x in lite.execute(q).fetchall()]
                total += 1
                got = ask(q)
                if "group_concat" in q and isinstance(got, list): # (the order of its rows is not said)
                    got, want = ([[",".join(sorted(v.split(","))) if isinstance(v, str) else v for v in x] for x in y] for y in (got, want))
                if " ORDER BY " not in q and " GROUP BY " not in q and isinstance(got, list):
                    other += got != want
                    got, want = (sorted(x, key=repr) for x in (got, want))
                if got != want:
                    bad += 1
                    print(f"seed {seed}: {q}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")
            if session:
                session.stdin.close()
                bad += session.wait() != 0
        lite.close()
    print(f"{total} {'queries' if a.memory else 'processes'}, {bad} differ" + (f" ({other} in another order)" if other else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
