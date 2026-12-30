#!/usr/bin/env python3
"""FROM clauses of random shape against sqlite3: 2 to 5 tables, views, WITH
tables and subqueries joined by commas, [INNER|CROSS|LEFT|RIGHT|FULL] JOIN
with ON, USING or NATURAL, in brackets at any place and depth (also with an
alias); *, t.*, qualified and plain columns, rowids, WHERE, aggregates.
Rows are compared sorted; both failing counts as equal.

  tools/probe_join_shapes.py [--bin B] [--rounds N] [--seed S]
"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument('--bin', default='./minidb')
ap.add_argument('--rounds', type=int, default=20)
ap.add_argument('--seed', type=int, default=0)
args = ap.parse_args()
binp, rounds, first = args.bin, args.rounds, args.seed
TABLES = {'a': ['id', 'x', 'p'], 'b': ['id', 'x', 'q'], 'c': ['x', 'y'], 'd': ['id', 'y', 'r'], 'v': ['x', 'n']}
bad = total = both = looser = 0


class Gen:
    def __init__(self, r):
        self.r, self.n = r, 0

    def leaf(self):
        """(text, [(alias, columns)])"""
        r = self.r
        t = r.choice(list(TABLES))
        self.n += 1
        al = f"{t}{self.n}"
        k = r.random()
        if k < 0.12: return f"(SELECT {', '.join(TABLES[t])} FROM {t}) AS {al}", [(al, TABLES[t])]
        if k < 0.2: return f"({t}) AS {al}", [(al, TABLES[t])]  # (SQLite forgets an alias inside the brackets)
        return f"{t} AS {al}", [(al, TABLES[t])]

    def on(self, left, right):
        r = self.r
        la, lc = r.choice(left)
        ra, rc = r.choice(right)
        both = [c for c in lc if c in rc]
        c, d = (r.choice(both),) * 2 if both and r.random() < 0.8 else (r.choice(lc), r.choice(rc))
        s = f"{la}.{c} = {ra}.{d}"
        if r.random() < 0.2: s += f" AND {r.choice(left + right)[0]}.x > 1"
        return s

    def tree(self, n):
        """n leaves joined, brackets now and then."""
        r = self.r
        m = 1 if n < 3 or r.random() < 0.7 else 2
        text, cols = self.leaf() if m == 1 else self.group(2)
        left = n - m
        inside = False  # there are bracketed joins that SQLite makes a table of (all but the first item)
        while left > 0:
            m = 1 if left < 2 or r.random() < 0.65 else 2
            rt, rc = self.leaf() if m == 1 else self.group(m)
            table, inside = inside, inside or m > 1
            left -= m
            kind = r.choice(['JOIN', 'INNER JOIN', 'LEFT JOIN', 'LEFT JOIN', 'RIGHT JOIN', 'FULL JOIN', 'CROSS JOIN', ','])
            k = r.random()
            if kind == ',' or kind == 'CROSS JOIN' and k < 0.5:
                text += f" {kind} {rt}" if kind != ',' else f", {rt}"
            elif k < 0.12 and not (table and m > 1):  # (NATURAL between two of them also goes by "id:1", SQLite's name for a second id)
                text += f" NATURAL {kind} {rt}"
            elif k < 0.35:
                common = [c for c in ('id', 'x', 'y') if any(c in cs for _, cs in cols) and any(c in cs for _, cs in rc)]
                text += f" {kind} {rt} USING ({r.choice(common)})" if common else f" {kind} {rt} ON 1"
            else:
                text += f" {kind} {rt} ON {self.on(cols, rc)}"
            cols = cols + rc
        return text, cols

    def group(self, n):
        t, c = self.tree(n)
        if self.r.random() < 0.1:
            self.n += 1
            al = f"g{self.n}"
            return f"({t}) AS {al}", [(al, sorted({x for _, cs in c for x in cs}))]
        return f"({t})", c


def queries(r):
    out = []
    for _ in range(40):
        g = Gen(r)
        frm, cols = g.tree(r.choice([2, 3, 3, 4, 5]))
        k = r.random()
        al, cs = r.choice(cols)
        if k < 0.4: sel = '*'
        elif k < 0.5: sel = f"{al}.*"
        elif k < 0.6: sel = ', '.join(sorted({c for _, x in cols for c in x}))
        elif k < 0.75: sel = ', '.join(f"{a}.{r.choice(x)}" for a, x in cols)
        elif k < 0.8 and al[0] != 'v' and al[0] != 'g' and 'SELECT' not in frm: sel = f"{al}.rowid, {al}.x" if 'x' in cs else f"{al}.rowid"
        else: sel = f"count(*), count({al}.{cs[0]}), sum({al}.{cs[-1]})"
        w = r.choice(['', '', '', f" WHERE {al}.{cs[0]} IS NULL", f" WHERE {al}.{cs[0]} > 1", f" WHERE {r.choice(['x', 'id', 'y'])} = 2",
                      f" WHERE {al}.{cs[-1]} IS NOT NULL"])
        out.append(f"SELECT {sel} FROM {frm}{w}")
    return out


for seed in range(first, first + rounds):
    r = random.Random(seed)

    def val():
        return 'NULL' if r.random() < 0.15 else str(r.randint(0, 4))

    setup = ["CREATE TABLE a (id INTEGER PRIMARY KEY, x INT, p TEXT)", "CREATE TABLE b (id INTEGER PRIMARY KEY, x INT, q TEXT)",
             "CREATE TABLE c (x INT, y INT)", "CREATE TABLE d (id INTEGER PRIMARY KEY, y INT, r TEXT)",
             "CREATE VIEW v AS SELECT x, count(*) AS n FROM a GROUP BY x"]
    for t, n in (('a', 5), ('b', 5), ('d', 4)):
        for i in range(r.randint(0, n)): setup.append(f"INSERT INTO {t} VALUES ({i + 1}, {val()}, '{t}{i}')")
    for i in range(r.randint(0, 4)): setup.append(f"INSERT INTO c VALUES ({val()}, {val()})")
    if seed % 3 == 1: setup += ["CREATE INDEX a_x ON a (x)", "CREATE INDEX b_x ON b (x)"]
    qs = queries(r)
    out = subprocess.run([binp, '--json'], input=";\n".join(setup + qs) + ";\n", capture_output=True, text=True).stdout.strip().split("\n")
    db = sqlite3.connect(':memory:', isolation_level=None)
    for s in setup: db.execute(s)
    if len(out) != len(setup) + len(qs):
        print('BAD', seed, 'lines', len(out), 'of', len(setup) + len(qs))
        bad += 1
    for q, o in zip(qs, out[len(setup):]):
        total += 1
        try: ref = ('ok', sorted([list(x) for x in db.execute(q).fetchall()], key=str))
        except Exception as e: ref = ('err', str(e))
        d = json.loads(o)
        got = ('ok', sorted(d.get('rows', []), key=str)) if d['ok'] else ('err', d['error']['message'])
        if got[0] == ref[0] == 'err':
            both += 1
            continue
        # (SQLite's `*` after a RIGHT JOIN's USING, for one; `g.*` of a bracketed join; here a name that a
        # bracketed join has twice, which its RIGHT JOIN's USING merges)
        if (ref[0] == 'err' and (ref[1].startswith('ambiguous') or 'no such table: g' in ref[1])) or (got[0] == 'err' and got[1].startswith('ambiguous') and 'RIGHT JOIN' in q and ') AS g' in q):
            looser += 1
            continue
        # (SQLite calls the second x of an aliased bracketed join x:1, and NATURAL joins by that name too)
        if got != ref and ' NATURAL ' in q and ') AS g' in q:
            looser += 1
            continue
        if got != ref:
            bad += 1
            if bad <= 6: print('BAD', seed, q, '\n   minidb', str(got)[:300], '\n   sqlite', str(ref)[:300])
print(total, 'queries', bad, 'differ', both, 'fail in both,', looser, 'ambiguous names only in one')
sys.exit(bad != 0)
