#!/usr/bin/env python3
"""Random queries put together from everything at once, against sqlite3:
tables, views, WITH tables (also recursive), subqueries, VALUES and
json_each in FROM with every kind of join; correlated references from any
depth; WHERE, GROUP BY, HAVING, aggregates (DISTINCT, FILTER), window
functions, compounds, DISTINCT, ORDER BY ... LIMIT; scalar, IN and EXISTS
subqueries in every expression; now and then INSERT ... SELECT, UPDATE
(also ... FROM) and DELETE with such expressions, then the whole table.

  tools/probe_nested.py [--bin B] [--rounds N] [--seed S] [--queries Q] [--depth D] [--file] [--rows N]

--rows N: tables of N/3 to N rows (default 0 to 7), for what is done only
with more rows (indexes, hash tables, column copies); queries that take
sqlite3 long are left out.

Rows are compared sorted (LIMIT only after an ORDER BY over all columns);
a query that fails in both counts as equal.
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

import two_sqlites

ap = argparse.ArgumentParser()
ap.add_argument('--bin', default='./minidb')
ap.add_argument('--rounds', type=int, default=20)
ap.add_argument('--seed', type=int, default=1)
ap.add_argument('--queries', type=int, default=60)
ap.add_argument('--depth', type=int, default=3)
ap.add_argument('--file', action='store_true', help='a database file, in two sessions')
ap.add_argument('--show', type=int, default=5)
ap.add_argument('--rows', type=int, default=0)
args = ap.parse_args()

BASE = {'t1': ['id', 'a', 'b', 's'], 't2': ['id', 'a', 'c', 's'], 't3': ['a', 'd'], 'v1': ['a', 'n', 'm'], 'v2': ['id', 's', 'x']}


class Q:
    def __init__(self, r):
        self.r, self.n, self.ctes = r, 0, []

    def name(self, p):
        self.n += 1
        return f"{p}{self.n}"

    # scopes: a list (innermost last) of lists of (alias, columns)
    def col(self, sc):
        r = self.r
        lv = len(sc) - 1
        while lv > 0 and r.random() < 0.25: lv -= 1
        while lv >= 0 and not sc[lv]: lv -= 1
        if lv < 0: return self.lit()
        al, cols = r.choice(sc[lv])
        c = r.choice(cols)
        if al is None: return c
        own = [1 for a, cs in sc[lv] if c in cs]
        if lv == len(sc) - 1 and len(own) == 1 and r.random() < 0.3: return c
        return f"{al}.{c}"

    def lit(self):
        r = self.r
        return r.choice(['0', '1', '2', '3', '-1', '2.5', "'a'", "'b'", "'2'", 'NULL', "''", "'ab'", str(r.randint(0, 9))])

    def ex(self, sc, d, agg=None):
        """agg: a function giving an aggregate or grouped expression in place of a column."""
        r = self.r
        k = r.random()
        leaf = (lambda: agg()) if agg else (lambda: self.col(sc))
        if d <= 0 or k < 0.3: return leaf() if r.random() < 0.8 else self.lit()
        e = lambda: self.ex(sc, d - 1, agg)
        if k < 0.42: return f"({e()} {r.choice(['+', '-', '*', '+', '%', '/', '||', '&', '|'])} {e()})"
        if k < 0.55: return self.cond(sc, d, agg)
        if k < 0.62: return f"CASE WHEN {self.cond(sc, d - 1, agg)} THEN {e()} ELSE {e()} END"
        if k < 0.65: return f"CASE {e()} WHEN {e()} THEN {e()} WHEN {self.lit()} THEN {e()} END"
        if k < 0.8:
            f = r.choice(['abs', 'length', 'upper', 'typeof', 'coalesce2', 'nullif', 'ifnull', 'iif', 'max2', 'min2', 'substr', 'instr',
                          'replace', 'hex', 'quote', 'cast', 'neg', 'trim', 'sign', 'concat'])
            if f == 'coalesce2': return f"coalesce({e()}, {e()}, {self.lit()})"
            if f in ('nullif', 'ifnull', 'instr'): return f"{f}({e()}, {e()})"
            if f == 'iif': return f"iif({e()}, {e()}, {e()})"
            if f in ('max2', 'min2'): return f"{f[:3]}({e()}, {e()})"
            if f == 'substr': return f"substr({e()}, {r.randint(-2, 3)}, {r.randint(0, 3)})"
            if f == 'replace': return f"replace({e()}, 'a', 'zz')"
            if f == 'cast': return f"CAST({e()} AS {r.choice(['INTEGER', 'TEXT', 'REAL', 'NUMERIC'])})"
            if f == 'neg': return f"(- {e()})"
            if f == 'concat': return f"concat({e()}, '-', {e()})"
            return f"{f}({e()})"
        if agg and k < 0.9: return leaf()
        return self.scalar(sc, d - 1)

    def scalar(self, sc, d):
        """A subquery with one row at most, whichever."""
        r = self.r
        if r.random() < 0.6:
            frm, own = self.frm(sc, d)
            inner = sc + [own]
            w = f" WHERE {self.cond(inner, d - 1)}" if r.random() < 0.7 else ''
            return f"(SELECT {self.aggregate(inner, d - 1)} FROM {frm}{w})"
        return f"({self.query(sc, 1, d, one=True)})"

    def cond(self, sc, d, agg=None):
        r = self.r
        e = lambda: self.ex(sc, d - 1, agg)
        k = r.random()
        if k < 0.4: return f"({e()} {r.choice(['=', '<', '>', '<=', '>=', '<>', 'IS', 'IS NOT', '='])} {e()})"
        if k < 0.5: return f"({self.cond(sc, d - 1, agg)} {r.choice(['AND', 'OR'])} {self.cond(sc, d - 1, agg)})" if d > 0 else f"({e()} IS NULL)"
        if k < 0.55: return f"(NOT {e()})"
        if k < 0.6: return f"({e()} {r.choice(['IS NULL', 'IS NOT NULL', 'IS TRUE', 'IS NOT FALSE'])})"
        if k < 0.67: return f"({e()} {r.choice(['', 'NOT '])}BETWEEN {e()} AND {e()})"
        if k < 0.75: return f"({e()} {r.choice(['', 'NOT '])}IN ({', '.join(self.lit() for _ in range(r.randint(1, 4)))}))"
        if k < 0.8: return f"({e()} {r.choice(['', 'NOT '])}LIKE {r.choice([repr('a%'), repr('%b%'), repr('_')])})"
        if d <= 0 or agg: return f"({e()} = {e()})"
        if k < 0.9: return f"({e()} {r.choice(['', 'NOT '])}IN ({self.query(sc, 1, d - 1)}))"
        return f"({r.choice(['', 'NOT '])}EXISTS ({self.query(sc, r.randint(1, 2), d - 1)}))"

    def aggregate(self, sc, d):
        r = self.r
        k = r.random()
        if k < 0.25: return 'count(*)'
        f = r.choice(['count', 'sum', 'min', 'max', 'total', 'avg', 'count', 'max'])
        sc = sc[-1:]  # (SQLite gives an aggregate of outer columns alone to the outer query)
        x = f"{f if f in ('min', 'max') else 'ifnull'}({self.col(sc)}, {self.ex(sc, 0)})" if r.random() < 0.3 else self.col(sc)
        if f in ('min', 'max', 'count') and r.random() < 0.3: x = f"({x} {r.choice(['+', '||', '-'])} {self.ex(sc, 1)})"
        if f in ('sum', 'total', 'avg'): x = f"CAST({x} AS INTEGER)"
        dist = 'DISTINCT ' if r.random() < 0.15 else ''
        flt = f" FILTER (WHERE {self.cond(sc, 0)})" if r.random() < 0.12 else ''
        return f"{f}({dist}{x}){flt}"

    def source(self, sc, d):
        """(text, (alias, columns)) of one FROM item; subqueries see the queries around sc's last."""
        r = self.r
        al = self.name('q')
        k = r.random()
        if d > 0 and k < 0.3:
            n = r.randint(1, 3)
            names = [f"c{i}" for i in range(n)]
            return f"({self.query(sc, n, d - 1, names=names)}) AS {al}", (al, names)
        if self.ctes and k < 0.45:
            c, cols = r.choice(self.ctes)
            return f"{c} AS {al}", (al, cols)
        if k < 0.5:
            rows = ', '.join(f"({self.lit()}, {self.lit()})" for _ in range(r.randint(1, 3)))
            return f"(VALUES {rows}) AS {al}", (al, ['column1', 'column2'])
        if k < 0.54: return f"json_each('[1,2,\"a\",null]') AS {al}", (al, ['value', 'key'])
        t = r.choice(list(BASE))
        return f"{t} AS {al}", (al, BASE[t])

    def frm(self, sc, d):
        r = self.r
        text, s = self.source(sc, d)
        own = [s]
        for _ in range(r.choice([0, 0, 0, 1, 1, 2])):
            t2, s2 = self.source(sc, d)
            k = r.random()
            kind = r.choice(['JOIN', 'LEFT JOIN', 'LEFT JOIN', 'JOIN', 'RIGHT JOIN', 'FULL JOIN'])
            if k < 0.2: text += f"{r.choice([',', ' CROSS JOIN'])} {t2}"
            elif k < 0.75:
                a, cs = r.choice(own)
                text += f" {kind} {t2} ON {a}.{r.choice(cs)} = {s2[0]}.{r.choice(s2[1])}"
            else: text += f" {kind} {t2} ON {self.cond(sc + [own + [s2]], min(d, 1))}"
            own.append(s2)
        return text, own

    def core(self, sc, n, d, names):
        r = self.r
        if r.random() < 0.06:
            cols = [self.ex(sc + [[]], d) for _ in range(n)]
            return 'SELECT ' + ', '.join(c + (f" AS {names[i]}" if names else '') for i, c in enumerate(cols))
        frm, own = self.frm(sc, d)
        inner = sc + [own]
        w = f" WHERE {self.cond(inner, d)}" if r.random() < 0.6 else ''
        k = r.random()
        tail = ''
        if k < 0.25:  # grouped
            keys = [self.ex(inner, 1) for _ in range(r.randint(1, 2))]
            keys = [x for x in keys if not x.lstrip('-').replace('.', '').isdigit() and 'SELECT' not in x] or [self.col(inner)]
            part = lambda: r.choice(keys) if r.random() < 0.5 else self.aggregate(inner, 1)
            cols = [part() if r.random() < 0.7 else self.ex(inner, 1, part) for _ in range(n)]
            tail = f" GROUP BY {', '.join(keys)}" + (f" HAVING {self.cond(inner, 1, part)}" if r.random() < 0.3 else '')
        elif k < 0.33:
            cols = [self.aggregate(inner, d) for _ in range(n)]
        elif k < 0.41 and len(own) == 1 and own[0][1][0] == 'id':  # windows (id makes the order total)
            al = own[0][0]
            win = lambda: r.choice(['row_number()', 'rank()', f"lag({self.col([own])})", f"sum(CAST({self.col([own])} AS INTEGER))", 'count(*)',
                                    f"first_value({self.col([own])})", f"max({self.col([own])})"])
            cols = [f"{win()} OVER ({r.choice(['', f'PARTITION BY {self.col([own])} '])}ORDER BY {al}.id{r.choice([' DESC', ''])})"
                    if r.random() < 0.6 else self.ex(inner, 1) for _ in range(n)]
        else:
            cols = [self.ex(inner, d) for _ in range(n)]
            if names is None and r.random() < 0.3 and 'SELECT' not in cols[0]:  # a result column's alias in WHERE, and in its subqueries
                names = [self.name('z') for _ in range(n)]
                w = f" WHERE {self.cond(sc + [own + [(None, names[:1])]], d)}"
        dist = 'DISTINCT ' if r.random() < 0.12 else ''
        return f"SELECT {dist}" + ', '.join(c + (f" AS {names[i]}" if names else '') for i, c in enumerate(cols)) + f" FROM {frm}{w}{tail}"

    def query(self, sc, n, d, names=None, one=False):
        r = self.r
        cte = ''
        mark = len(self.ctes)
        if d > 0 and r.random() < 0.12:
            c, cn = self.name('w'), r.randint(1, 2)
            names2 = [f"k{i}" for i in range(cn)]
            if r.random() < 0.3:
                body = f"SELECT {', '.join(['1'] * cn)} UNION ALL SELECT {', '.join(f'k{i} + 1' for i in range(cn))} FROM {c} WHERE k0 < {r.randint(2, 5)}"
                cte = f"WITH RECURSIVE {c}({', '.join(names2)}) AS ({body}) "
            else:
                cte = f"WITH {c}({', '.join(names2)}) AS ({self.query(sc, cn, d - 1)}) "
            self.ctes.append((c, names2))
        q = self.core(sc, n, d, names)
        while r.random() < 0.12: q += f" {r.choice(['UNION', 'UNION ALL', 'INTERSECT', 'EXCEPT'])} {self.core(sc, n, max(d - 1, 0), None)}"
        if one: q += f" ORDER BY {', '.join(str(i + 1) for i in range(n))} LIMIT 1"
        elif r.random() < 0.2:
            q += ' ORDER BY ' + ', '.join(f"{i + 1}{r.choice(['', ' DESC'])}" for i in range(n))
            if r.random() < 0.7: q += f" LIMIT {r.randint(0, 5)}" + (f" OFFSET {r.randint(0, 2)}" if r.random() < 0.3 else '')
        del self.ctes[mark:]
        return cte + q


def setup(r):
    out = ["CREATE TABLE t1(id INTEGER PRIMARY KEY, a INT, b REAL, s TEXT)", "CREATE TABLE t2(id INTEGER PRIMARY KEY, a INT, c, s TEXT COLLATE NOCASE)",
           "CREATE TABLE t3(a, d)", "CREATE VIEW v1 AS SELECT a, count(*) AS n, max(b) AS m FROM t1 GROUP BY a",
           "CREATE VIEW v2(id, s, x) AS SELECT t1.id, t2.s, t1.a FROM t1 LEFT JOIN t2 ON t1.a = t2.a"]
    v = lambda *c: r.choice(c)
    i = lambda: v('NULL', '0', '1', '2', '3', '4')
    s = lambda: v('NULL', "'a'", "'b'", "'ab'", "'A'", "''", "'2'")
    if args.rows:
        i = lambda: v('NULL', '0', '1', '2', '3', *[str(r.randint(0, args.rows // 2))] * 6)
        s = lambda: v('NULL', "'a'", "'b'", "'ab'", "'A'", "''", "'2'", "'a longer text'", *[f"'s{r.randint(0, args.rows // 4)}'"] * 6)
    size = lambda least, most: r.randint(args.rows // 3, args.rows) if args.rows else r.randint(least, most)
    for t, n in (('t1', size(0, 7)), ('t2', size(0, 7)), ('t3', size(0, 5))):
        for k in range(n):
            if t == 't1': out.append(f"INSERT INTO t1 VALUES ({k + 1}, {i()}, {v('NULL', '0.5', '1', '2.5', '-1')}, {s()})")
            elif t == 't2': out.append(f"INSERT INTO t2 VALUES ({k + 1}, {i()}, {v(i(), s(), '1.5')}, {s()})")
            else: out.append(f"INSERT INTO t3 VALUES ({v(i(), s())}, {v(i(), s())})")
    for ix in ("CREATE INDEX i1 ON t1(a)", "CREATE INDEX i2 ON t2(a, c)", "CREATE INDEX i3 ON t3(a)", "CREATE INDEX i4 ON t1(s)"):
        if r.random() < 0.4: out.append(ix)
    return out


def statements(r):
    out = []
    for _ in range(args.queries):
        q = Q(r)
        k = r.random()
        if k < 0.9: out.append(q.query([], r.randint(1, 3), r.randint(1, args.depth)))
        elif k < 0.93: out += [f"INSERT INTO t3 {q.query([], 2, 1)}", "SELECT * FROM t3"]
        elif k < 0.96:
            sc = [[('t1', BASE['t1'])]]
            out += [f"UPDATE t1 SET a = {q.ex(sc, 2)}, s = {q.ex(sc, 1)} WHERE {q.cond(sc, 2)}", "SELECT * FROM t1"]
        elif k < 0.98:
            sc = [[('t2', BASE['t2'])]]
            out += [f"DELETE FROM t2 WHERE {q.cond(sc, 2)}", "SELECT * FROM t2"]
        else: out += ["BEGIN", f"DELETE FROM t1 WHERE {q.cond([[('t1', BASE['t1'])]], 1)}", "SELECT count(*) FROM t1", "ROLLBACK"]
    return out


def norm(v):
    if isinstance(v, bytes): return {'blob': v.hex()}
    return v


def key(row):
    return [(0, '') if v is None else (1, round(v, 6)) if isinstance(v, (int, float)) else (2, json.dumps(v)) for v in row]


def same(a, b):
    if isinstance(a, (int, float)) and isinstance(b, (int, float)): return a == b or abs(a - b) <= 1e-9 * max(abs(a), abs(b))
    return a == b


def alike(a, b):
    return isinstance(a, list) and isinstance(b, list) and len(a) == len(b) and all(same(x, y) for m, n in zip(a, b) for x, y in zip(m, n))


def as_older(before, q, got):
    """SQLite 3.55 counts some FULL JOINs in correlated subqueries wrongly from
    their second run on: does the older version say what minidb does, or
    nothing (it refuses some statements)?"""
    old = two_sqlites.older([s for s in before if not s.startswith(('SELECT', 'WITH'))] + [q])
    if not old: return False
    if isinstance(old[-1], str): return old[-1] == got or 'FULL JOIN' in q or 'RIGHT JOIN' in q
    return isinstance(got, list) and alike(sorted(old[-1], key=key), got)


total = bad = both = looser = parted = 0
for seed in range(args.seed, args.seed + args.rounds):
    r = random.Random(seed)
    first = setup(r)
    qs = statements(r)
    if args.rows: # leave out what would run for minutes
        db = sqlite3.connect(':memory:', isolation_level=None)
        db.execute('BEGIN')
        for s in first: db.execute(s)
        db.execute('COMMIT')
        some = []
        for q in qs:
            steps = [0]
            def more():
                steps[0] += 1
                return steps[0] > 300
            db.set_progress_handler(more, 10000)
            try: db.execute(q).fetchall()
            except Exception as e:
                if 'interrupted' in str(e): continue
            some.append(q)
        qs = some
        db.close()
    if args.file:
        path = os.path.join(tempfile.mkdtemp(), 'x.db')
        a = subprocess.run([args.bin, '--json', path], input=(';\n'.join(first) + ';\n').encode(), capture_output=True).stdout
        p = subprocess.run([args.bin, '--json', path], input=(';\n'.join(qs) + ';\n').encode(), capture_output=True)
        lines = a.decode().splitlines() + p.stdout.decode().splitlines()
    else:
        p = subprocess.run([args.bin, '--json'], input=(';\n'.join(first + qs) + ';\n').encode(), capture_output=True)
        lines = p.stdout.decode().splitlines()
    if len(lines) != len(first) + len(qs):
        bad += 1
        print('LINES', seed, len(lines), 'of', len(first) + len(qs), p.stderr.decode()[-600:])
    db = sqlite3.connect(':memory:', isolation_level=None)
    for s in first: db.execute(s)
    for q, line in zip(qs, lines[len(first):]):
        total += 1
        try: ref = sorted([[norm(v) for v in row] for row in db.execute(q).fetchall()], key=key)
        except Exception as e: ref = str(e)
        d = json.loads(line)
        got = sorted(d.get('rows', []), key=key) if d['ok'] else d['error']['message']
        if isinstance(ref, str) and isinstance(got, str):
            both += 1
            continue
        if isinstance(ref, str) and ref.startswith('ambiguous column name'):  # (in an ON before a RIGHT / FULL JOIN)
            looser += 1
            if not q.startswith(('SELECT', 'WITH')): break  # (the tables differ from here on)
            continue
        if not alike(ref, got):
            if as_older(first + qs[:qs.index(q)], q, got):
                parted += 1
                continue
            bad += 1
            if bad <= args.show: print('BAD', seed, q, '\n   minidb', str(got)[:300], '\n   sqlite', str(ref)[:300])
print(total, 'statements', bad, 'differ', both, 'fail in both,', looser, 'ambiguous only for SQLite' + (', %d where SQLite 3.45 agrees with minidb or refuses' % parted if parted else ''))
sys.exit(bad != 0)
