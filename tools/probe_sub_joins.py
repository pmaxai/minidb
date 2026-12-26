#!/usr/bin/env python3
"""Correlated subqueries that join large tables, against sqlite3: EXISTS, IN,
aggregates, ORDER BY … LIMIT, groups and DISTINCT over two to four tables,
the outer row's value in WHERE or ON of any of them. Where the order of the
rows does not show, or they are sorted, the loops go by the tables' real
sizes (joinown.c), chosen in the first run for all others. Also the same
joins with constants in place of the outer row's values, and in UPDATE and
DELETE. Where the order does show (group_concat, DISTINCT, windows, rows as
they come: joinsort.c) the values have to be the same, and it is counted how
often they come as from sqlite3 (for tables this large they need not).

  tools/probe_sub_joins.py [--bin ./minidb] [--rounds N] [--queries N] [--rows N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TABLES = {
    "o": "(id INTEGER PRIMARY KEY, cust INT, pri TEXT, amt REAL, day TEXT)",
    "l": "(oid INT, n INT, part INT, qty INT, note TEXT COLLATE NOCASE, PRIMARY KEY (oid, n))",
    "p": "(id INTEGER PRIMARY KEY, name TEXT, kind INT, x)",
    "c": "(id INTEGER PRIMARY KEY, nk INT, name TEXT, x, city TEXT)",
}
INDEXES = ["CREATE INDEX oc ON o (cust)", "CREATE INDEX oca ON o (cust, amt)", "CREATE INDEX od ON o (day)", "CREATE INDEX lp ON l (part)", "CREATE INDEX lq ON l (qty, part)", "CREATE INDEX pk ON p (kind)", "CREATE INDEX pn ON p (name)"]


def rows_of(r, n):
    no, nl, npa, nc = n, 2 * n, n * 5 // 6, n // 20
    lone = r.random() < 0.3  # (values of any type, and rows without a partner)
    day = lambda: "2026-%02d-%02d" % (r.randint(1, 12), r.randint(1, 28))
    one = lambda v: r.choice([v] * 12 + [None, str(v), v + 0.5]) if lone else v
    o = [[i, one(r.randint(1, nc) if r.random() < 0.7 else r.randint(1, 5)), "p%d" % r.randint(0, 4), r.randint(0, 9999) / 100, day()] for i in range(1, no + 1)]
    seen, ls = set(), []
    while len(ls) < nl:
        k = (r.randint(1, no), r.randint(0, 9))
        if k not in seen:
            seen.add(k)
            ls.append([k[0], k[1], one(r.randint(1, npa)), r.randint(0, 50), r.choice(["Red", "red", "blue", "x%d" % r.randint(0, 99), None])])
    p = [[i, "part %d" % (i * 7 % npa), r.randint(0, 200), r.choice([None, i, str(i), i + 0.5])] for i in range(1, npa + 1)]
    c = [[i, r.randint(0, 24), "name%d" % i, r.choice([i, i, str(i), float(i), None]), "p%d" % r.randint(0, 6)] for i in range(1, nc + 1)]
    return {"o": o, "l": ls, "p": p, "c": c}


def join(r):
    """FROM and WHERE, and the tables in it."""
    ts = r.choice([["o", "l"], ["o", "l"], ["o", "l", "p"], ["o", "l", "p"], ["o", "l", "p"], ["l", "p"], ["o", "l", "p", "n"]])
    on = {("o", "l"): "l.oid = o.id", ("l", "p"): "p.id = l.part", ("o", "n"): "n.id = o.cust"}
    order = ts[:]
    if r.random() < 0.6:
        r.shuffle(order)
    where, frm, placed = [], "", []
    for t in order:
        terms = [w for (a, b), w in on.items() if t in (a, b) and (a in placed or b in placed)]
        name = "c n" if t == "n" else t
        if not placed:
            frm = name
        elif r.random() < 0.15:
            frm += ", " + name
            where += terms
        elif terms and r.random() < 0.12:
            frm += f" LEFT JOIN {name} ON " + " AND ".join(terms)
        else:
            frm += f" JOIN {name}" + (" ON " + " AND ".join(terms) if terms else "")
        placed.append(t)
    outer = [w for t, w in [("o", "o.cust = c.id"), ("o", "o.cust = c.id"), ("o", "c.id = o.cust"), ("o", "o.cust = c.x"), ("o", "o.cust = c.id AND o.pri = c.city"), ("o", "o.id = c.id * 3"), ("o", "o.cust IN (c.id, c.id + 1)"),
                            ("o", "o.cust = c.id AND o.day > '2026-06-15'"), ("o", "o.cust = c.id AND o.amt < c.nk * 4"), ("l", "l.part = c.id"), ("l", "l.part = c.x"), ("l", "l.oid = c.id AND l.n > 2"), ("p", "p.kind = c.id"), ("p", "p.name = 'part ' || c.id"),
                            ("p", "p.kind = c.nk AND p.x IS NOT NULL"), ("l", "l.oid BETWEEN c.id AND c.id + 2")] if t in ts]
    where.append(r.choice(outer))
    more = [w for t, w in [("l", "l.qty = 7"), ("l", "l.qty > 25"), ("p", "p.kind < 100"), ("p", "p.name LIKE '%1%'"), ("o", "o.pri = 'p2'"), ("l", "l.note = 'RED'"), ("o", "o.amt > 50"), ("p", "p.kind = 3"), ("n", "n.nk < 12"), ("l", "l.part IN (SELECT id FROM p WHERE kind < 40)"),
                           ("n", "n.nk <> c.nk"), ("l", "l.qty < c.nk * 3")] if t in ts]
    where += r.sample(more, r.choice([0, 0, 1, 1, 2]) if len(more) > 1 else 0)
    r.shuffle(where)
    return frm, " AND ".join(where), ts


VALUES = {"o": ["o.id", "o.cust", "o.pri", "o.amt", "o.day"], "l": ["l.oid", "l.part", "l.qty", "l.note", "l.qty * l.n"], "p": ["p.id", "p.name", "p.kind", "p.x"], "n": ["n.name", "n.nk"]}
KEY = {"o": "o.id", "l": "l.oid, l.n", "p": "p.id", "n": "n.id"}


def sub(r, kind=None):
    frm, where, ts = join(r)
    v = lambda: r.choice(VALUES[r.choice(ts)])
    whole = lambda: r.choice([x for x in ("o.id", "l.qty", "p.kind", "l.part", "n.nk") if x[0] in ts])
    keys = ", ".join(KEY[t] for t in ts)
    k = kind or r.choice(["agg"] * 5 + ["first"] * 3 + ["group", "distinct", "concat", "scalar"])
    if k == "exists":
        return f"EXISTS (SELECT {r.choice(['1', '*', v()])} FROM {frm} WHERE {where})"
    if k == "in":
        x = whole()
        return f"{r.choice(['c.id', 'c.nk', 'c.x', '7'])} {r.choice(['', '', 'NOT '])}IN (SELECT {x} FROM {frm} WHERE {where})"
    if k == "first":
        return f"(SELECT {v()} FROM {frm} WHERE {where} ORDER BY {v()}{r.choice(['', ' DESC'])}, {keys} LIMIT 1{r.choice(['', '', '', ' OFFSET 2'])})"
    if k == "group":
        g = v().replace("l.note", "lower(l.note)")  # (which of 'Red' and 'red' stands for both depends on the rows' order)
        return f"(SELECT {g} FROM {frm} WHERE {where} GROUP BY {g} ORDER BY {r.choice(['count(*)', f'sum({whole()})', 'count(*) DESC'])}, {g} LIMIT 1)"
    if k == "distinct":
        x = v().replace("l.note", "lower(l.note)")
        return f"(SELECT count(*) || '/' || group_concat(x) FROM (SELECT DISTINCT {x} AS x FROM {frm} WHERE {where} ORDER BY {x} LIMIT 5))"
    if k == "concat":
        x = whole()
        return f"(SELECT group_concat(x) FROM (SELECT {x} AS x FROM {frm} WHERE {where} ORDER BY {x}, {keys}))"
    if k == "scalar":
        return f"(SELECT count(*) + sum({whole()}) FROM {frm} WHERE {where} HAVING count(*) > 2)"
    end = v().replace("l.note", "lower(l.note)")
    e = lambda: r.choice(["count(*)", "count(*)", f"count({v()})", f"sum({whole()})", f"sum({whole()})", f"max({end})", f"min({end})", f"avg({whole()})", f"count(DISTINCT {v()})", f"total({whole()})"])
    return f"(SELECT {r.choice([e(), e(), f'coalesce({e()}, 0)', f'{e()} + {e()}'])} FROM {frm} WHERE {where})"


def constants(r, s, few):
    i = r.randint(1, few)
    for a, b in (("c.id", str(i)), ("c.nk", "7"), ("c.x", f"'{i}'"), ("c.city", "'p3'")):
        s = s.replace(a, b)
    return s


def shown(r, few):
    """A query whose result shows the order of the rows."""
    frm, where, ts = join(r)
    v = lambda: r.choice([x for x in VALUES[r.choice(ts)] if x != "l.note"])
    k = r.random()
    if k < 0.3:
        return f"SELECT c.id, (SELECT group_concat({v()}) FROM {frm} WHERE {where}) FROM c WHERE c.id < {few} ORDER BY c.id"
    if k < 0.4:
        return f"SELECT c.id, (SELECT count(*) FROM (SELECT DISTINCT {v()}, {v()} FROM {frm} WHERE {where})) FROM c WHERE c.id < {few} ORDER BY c.id"
    if k < 0.55:
        return constants(r, f"SELECT {v()}, {v()} FROM {frm} WHERE {where}", few)
    if k < 0.7:
        return constants(r, f"SELECT DISTINCT {v()}, {v()} FROM {frm} WHERE {where}", few)
    if k < 0.85 or "l" not in ts:
        g = v()
        return constants(r, f"SELECT {g}, group_concat({v()}), count(*) FROM {frm} WHERE {where} GROUP BY {g}", few)
    return constants(r, f"SELECT {v()}, sum(l.qty) OVER (PARTITION BY {v()}) FROM {frm} WHERE {where}", few)


def in_any_order(rows):
    return sorted(json.dumps([sorted(x.split(",")) if isinstance(x, str) else x for x in row]) for row in rows)


def query(r, few):
    k = r.random()
    if k < 0.1:  # the join alone, with constants
        return "SELECT " + constants(r, sub(r), few)
    if k < 0.4:
        return f"SELECT c.id, {sub(r)} FROM c WHERE c.id < {few} ORDER BY c.id"
    if k < 0.6:
        return f"SELECT c.id FROM c WHERE c.id < {few} AND {r.choice(['', 'NOT '])}{sub(r, 'exists')} ORDER BY c.id"
    if k < 0.78:
        return f"SELECT c.id FROM c WHERE c.id < {few} AND {sub(r, 'in')} ORDER BY c.id"
    if k < 0.9:
        return f"SELECT c.id FROM c WHERE c.id < {few} AND {sub(r, 'agg')} {r.choice(['> 3', 'IS NULL', '= 0', '> c.nk', '<= 4'])} ORDER BY c.id"
    if k < 0.95:
        return f"UPDATE c SET nk = {sub(r, 'agg')} WHERE id < {few}"
    return f"DELETE FROM c WHERE id > {few} AND id < {few + 10} AND {sub(r, 'exists')}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=5000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = bad = failed = late = orders = alike = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        load = []
        for t, rows in rows_of(r, a.rows).items():
            load.append(f"CREATE TABLE {t} {TABLES[t]}")
            for i in range(0, len(rows), 1000):
                load.append(f"INSERT INTO {t} VALUES " + ", ".join("(" + ", ".join("NULL" if v is None else repr(v) for v in row) + ")" for row in rows[i:i + 1000]))
        load += [i for i in INDEXES if r.random() < 0.2]
        for s in load:
            lite.execute(s)
        qs, want = [], []
        for _ in range(a.queries):
            free = r.random() < 0.25
            q, end = (shown if free else query)(r, 14), time.time() + 2
            lite.set_progress_handler(lambda: time.time() > end, 100000)
            try:
                want.append((free, [list(x) for x in lite.execute(q).fetchall()]))
                qs.append(q)
            except sqlite3.OperationalError as e:
                if "interrupted" in str(e):
                    late += 1
                else:
                    want.append((free, None))
                    qs.append(q)
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(load) + len(qs):
            print(f"seed {seed}: {len(out)} answers to {len(load) + len(qs)} statements")
            sys.exit(1)
        for q, (free, w), line in zip(qs, want, out[len(load):]):
            g = json.loads(line)
            total += 1
            if free and w is not None and g["ok"]:
                orders += 1
                alike += g["rows"] == w
                if in_any_order(g["rows"]) == in_any_order(w):
                    continue
            if w is None and not g["ok"]:
                failed += 1
            elif w is None or not g["ok"] or json.dumps(g.get("rows", [])) != json.dumps(w):
                bad += 1
                if bad <= 5:
                    print(f"seed {seed}: {q}\n  minidb {json.dumps(g.get('rows', g.get('error')))[:400]}\n  sqlite {json.dumps(w)[:400]}")
    print(f"{total} queries, {failed} fail in both, {bad} differ ({late} left out: sqlite3 takes too long); {alike} of {orders} in sqlite3's order")
    sys.exit(bad > 0)


main()
