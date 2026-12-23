#!/usr/bin/env python3
"""Looks for statements that are much slower than in sqlite3: random
queries over tables of some ten thousand rows (one table, joins with and
without equalities, groups, windows, subqueries, compounds, views, ORDER BY
with LIMIT), each timed in both (the second of two runs), the worst ones
listed by how many times slower minidb is. Answers are compared, too, as
sets of rows where no full ORDER BY fixes them. Exit 1 on a wrong answer.

usage: tools/probe_slow.py [--bin B] [--seed S] [--queries N] [--rows N] [--worst N] [--min MS]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import everyday  # noqa: E402

SETUP = """CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day TEXT, amount REAL, status TEXT, note TEXT, qty INT)
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT, vip INT, boss INT)
CREATE TABLE p (sku TEXT PRIMARY KEY, price REAL, kind TEXT)
CREATE INDEX o_cust ON o (cust)
CREATE INDEX o_day ON o (day, status)
CREATE INDEX c_city ON c (city)
CREATE VIEW totals AS SELECT cust, count(*) AS n, sum(amount) AS total FROM o GROUP BY cust
CREATE VIEW big AS SELECT id, cust, amount, day FROM o WHERE amount > 50"""


def fill(r, n):
    out = SETUP.split("\n")
    nc = n // 20
    q = lambda s: "NULL" if s is None else "'" + s + "'"
    rows = lambda t, xs: ["INSERT INTO %s VALUES " % t + ", ".join(xs[i:i + 1000]) for i in range(0, len(xs), 1000)]
    out += rows("c", ["(%d, 'cust %d', 'city %d', %d, %s)" % (i, r.randrange(nc), r.randrange(100), r.random() < 0.1, r.choice(["NULL", str(r.randint(1, nc))])) for i in range(1, nc + 1)])
    out += rows("p", ["('sku%05d', %.2f, 'kind %d')" % (i, r.random() * 100, r.randrange(12)) for i in range(nc)])
    out += rows("o", ["(%d, %d, date('2022-01-01', '+%d days'), %.2f, %s, %s, %s)" % (
        i, r.randint(1, nc + 5), r.randrange(900), r.random() * 100, q(r.choice(["open", "paid", "sent", "back"])),
        q(r.choice([None, "sku%05d" % r.randrange(nc), "note %d" % r.randrange(1000)])), r.choice(["NULL"] + [str(r.randint(1, 9))] * 9)) for i in range(1, n + 1)])
    return out


COND = {
    "o": ["o.cust = {c}", "o.cust < {c}", "o.day >= '2023-0{m}-01'", "o.day LIKE '2022-0{m}%'", "o.status = 'open'", "o.status IN ('open', 'sent')", "o.amount BETWEEN {a} AND {b}", "o.note LIKE '%{a}%'",
          "o.note IS NULL", "o.qty = {m}", "o.qty + 1 > {m}", "o.id % 7 = 3", "o.id > {i}", "length(o.note) > 7", "o.status <> 'paid' OR o.amount < {a}", "substr(o.day, 6, 2) = '0{m}'",
          "o.cust IN (SELECT id FROM c WHERE vip)", "o.amount > (SELECT avg(amount) FROM o)", "EXISTS (SELECT 1 FROM c z WHERE z.id = o.cust AND z.city = 'city {m}')",
          "o.amount > (SELECT avg(z.amount) FROM o z WHERE z.cust = o.cust)", "o.cust NOT IN (SELECT boss FROM c WHERE boss IS NOT NULL)", "coalesce(o.qty, 0) = {m}", "round(o.amount) = {a}"],
    "c": ["c.vip", "c.city = 'city {a}'", "c.name LIKE '%{m}'", "c.boss IS NULL", "c.city < 'city 3'", "c.id < {c}", "upper(c.name) LIKE 'CUST {m}%'", "c.id IN (SELECT cust FROM o WHERE amount > 99)",
          "(SELECT count(*) FROM o z WHERE z.cust = c.id) > 20", "NOT EXISTS (SELECT 1 FROM o z WHERE z.cust = c.id AND z.status = 'back')", "c.name || c.city LIKE '%1c%'"],
    "p": ["p.price > {a}", "p.kind = 'kind {m}'", "p.sku > 'sku00{a}'", "p.price < {m} OR p.kind IS NULL"],
}
AGG = ["count(*)", "sum(o.amount)", "avg(o.amount)", "min(o.day)", "max(o.id)", "count(DISTINCT o.cust)", "sum(o.qty)", "count(o.note)", "total(o.amount * o.qty)", "group_concat(o.qty)"]
KEYS = ["o.status", "o.cust", "o.day", "substr(o.day, 1, 7)", "o.qty", "o.cust % 10", "o.status, o.qty", "o.note", "o.day, o.status", "o.amount > 50"]


def cond(r, t, n):
    return r.choice(COND[t]).format(c=r.randint(1, n // 20), m=r.randint(1, 9), a=r.randint(10, 60), b=r.randint(60, 99), i=r.randint(1, n))


def where(r, ts, n, most=3):
    cs = [cond(r, r.choice(ts), n) for _ in range(r.randint(0, most))]
    return cs


def tail(r, order, ids):
    """ORDER BY … LIMIT …: (text, whether the order is fixed)"""
    k = r.random()
    if k < 0.3:
        return "", False
    full = r.random() < 0.7
    s = " ORDER BY %s%s%s" % (r.choice(order), r.choice(["", " DESC"]), ", " + ids if full else "")
    return s + (" LIMIT %d" % r.choice([1, 10, 100]) if r.random() < 0.7 else ""), full


def query(r, n):
    k = r.random()
    andw = lambda cs, word=" WHERE ": word + " AND ".join(cs) if cs else ""
    if k < 0.18:
        t, full = tail(r, ["o.amount", "o.day", "o.status", "o.cust", "o.note", "o.id", "length(o.note)"], "o.id")
        return "SELECT o.id, o.cust, %s FROM o%s%s" % (r.choice(["o.amount", "o.note", "o.day || o.status", "o.qty * 2"]), andw(where(r, "o", n)), t), full
    if k < 0.36:
        key = r.choice(KEYS)
        have = r.choice(["", "", " HAVING count(*) > %d" % r.choice([1, 20, 200])])
        t = r.choice(["", " ORDER BY %s" % key, " ORDER BY %s" % key, " ORDER BY 2 DESC, %s LIMIT 10" % key, " ORDER BY %s LIMIT 5" % key])
        return "SELECT %s, %s FROM o%s GROUP BY %s%s%s" % (key, ", ".join(r.sample(AGG, r.randint(1, 3))), andw(where(r, "o", n, 2)), key, have, t), " ORDER BY" in t
    if k < 0.60:
        kind, frm, ts = r.choice([
            ("oc", "o JOIN c ON c.id = o.cust", "oc"), ("oc", "o JOIN c ON c.id = o.cust", "oc"), ("oc", "c JOIN o ON o.cust = c.id", "oc"), ("oc", "o LEFT JOIN c ON c.id = o.cust AND c.vip", "oc"), ("oc", "c LEFT JOIN o ON o.cust = c.id AND o.status = 'back'", "oc"),
            ("oc", "o JOIN c ON c.name = 'cust ' || o.cust", "oc"), ("op", "o JOIN p ON p.sku = o.note", "op"), ("ocp", "o JOIN c ON c.id = o.cust JOIN p ON p.sku = o.note", "ocp"), ("ocp", "o JOIN c ON c.id = o.cust LEFT JOIN p ON p.sku = o.note", "ocp"),
            ("oc", "o JOIN c ON c.id = o.cust AND o.amount > c.id % 100", "oc"), ("oc", "c JOIN o ON o.id BETWEEN c.id AND c.id + 3", "oc"), ("oc", "o JOIN c ON c.boss = o.cust", "oc")])
        w = andw(where(r, ts, n))
        if r.random() < 0.4:
            return "SELECT %s FROM %s%s" % (", ".join(r.sample(AGG, 2)), frm, w), True
        if r.random() < 0.5:
            g = r.choice(["c.city", "c.id", "c.vip", "o.status"] if "c" in ts else ["p.kind", "p.sku", "o.status"])
            return "SELECT %s, %s FROM %s%s GROUP BY %s ORDER BY %s" % (g, ", ".join(r.sample(AGG, 2)), frm, w, g, r.choice([g, "2 DESC, " + g + " LIMIT 10"])), True
        ids = "o.id, c.id" if "c" in ts else "o.id"
        t, full = tail(r, ["o.amount", "o.day", "o.id"] + (["c.name", "c.city", "c.id"] if "c" in ts else ["p.price"]), ids)
        return "SELECT %s, o.amount FROM %s%s%s" % (ids, frm, w, t), full
    if k < 0.66:
        a, b = r.sample(["c a JOIN c b ON b.boss = a.id", "c a JOIN c b ON b.city = a.city AND b.id > a.id", "c a, c b WHERE a.id < 40 AND b.id > a.id", "c a JOIN c b ON b.id = a.boss JOIN c d ON d.id = b.boss",
                         "o a JOIN o b ON b.cust = a.cust AND b.id > a.id AND b.day = a.day", "o a JOIN o b ON b.id = a.id + 1"], 2)
        return "SELECT count(*), sum(b.id), max(a.id) FROM " + a, True
    if k < 0.78:
        w = r.choice(["row_number() OVER (PARTITION BY o.cust ORDER BY o.day, o.id)", "sum(o.amount) OVER (PARTITION BY o.cust ORDER BY o.id)", "rank() OVER (ORDER BY o.amount DESC)", "avg(o.amount) OVER (ORDER BY o.id ROWS 6 PRECEDING)",
                      "lag(o.amount) OVER (PARTITION BY o.status ORDER BY o.id)", "count(*) OVER (PARTITION BY o.day)", "ntile(4) OVER (ORDER BY o.amount, o.id)", "max(o.amount) OVER (PARTITION BY o.cust)", "sum(o.qty) OVER (ORDER BY o.day)"])
        inner = "SELECT o.id, o.cust, o.amount, %s AS w FROM o%s" % (w, andw(where(r, "o", n, 1)))
        return r.choice([inner + " ORDER BY o.id LIMIT 20", "SELECT count(*), sum(w) FROM (%s)" % inner, "SELECT * FROM (%s) WHERE w <= 2 ORDER BY id LIMIT 50" % inner, "SELECT cust, max(w) FROM (%s) GROUP BY cust ORDER BY 2 DESC, 1 LIMIT 10" % inner]), True
    if k < 0.88:
        return r.choice([
            "SELECT c.id, (SELECT max(o.amount) FROM o WHERE o.cust = c.id{w}) FROM c ORDER BY c.id", "SELECT c.name, t.total FROM c JOIN totals t ON t.cust = c.id{v} ORDER BY t.total DESC, c.id LIMIT 10",
            "SELECT * FROM totals WHERE cust = {i}", "SELECT count(*) FROM big JOIN c ON c.id = big.cust{v}", "SELECT t.n, count(*) FROM totals t GROUP BY t.n ORDER BY 1",
            "WITH x AS (SELECT o.cust, max(o.amount) AS m FROM o{f} GROUP BY o.cust) SELECT count(*), sum(o.id) FROM o JOIN x ON x.cust = o.cust AND x.m = o.amount",
            "WITH x AS (SELECT o.* FROM o{f}) SELECT x.status, count(*), (SELECT count(*) FROM x y WHERE y.qty = 3) FROM x GROUP BY 1 ORDER BY 1",
            "SELECT DISTINCT o.cust, o.status FROM o{f} ORDER BY 1, 2", "SELECT DISTINCT c.city FROM c JOIN o ON o.cust = c.id{f2} ORDER BY 1",
            "SELECT count(*) FROM o WHERE (o.cust, o.day) IN (SELECT cust, max(day) FROM o GROUP BY cust)"]).format(
                w=andw([cond(r, "o", n)], " AND ") if r.random() < 0.5 else "", v=andw([cond(r, "c", n)]), f=andw(where(r, "o", n, 2)), f2=andw(where(r, "oc", n, 2)), i=r.randint(1, n // 20)), True
    a = "SELECT o.cust FROM o" + andw(where(r, "o", n, 1))
    b = r.choice(["SELECT c.id FROM c" + andw(where(r, "c", n, 1)), "SELECT o.cust FROM o" + andw(where(r, "o", n, 1))])
    return "%s %s %s%s" % (a, r.choice(["UNION", "UNION ALL", "EXCEPT", "INTERSECT"]), b, r.choice([" ORDER BY 1", " ORDER BY 1 LIMIT 10"])), True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--queries", type=int, default=400)
    ap.add_argument("--rows", type=int, default=20000)
    ap.add_argument("--worst", type=int, default=25)
    ap.add_argument("--min", type=float, default=2.0, help="milliseconds below which nothing counts as slow")
    a = ap.parse_args()
    r = random.Random(a.seed)
    db = sqlite3.connect(":memory:", isolation_level=None)
    m = everyday.Mini(a.bin)
    for s in fill(r, a.rows):
        db.execute(s)
        m.run(s)
    same = lambda x, y: x == y or (isinstance(x, (int, float)) and isinstance(y, (int, float)) and abs(x - y) <= 1e-9 * max(abs(x), abs(y), 1))
    slow, wrong, total, skipped = [], 0, 0, 0
    for _ in range(a.queries):
        q, full = query(r, a.rows)
        stop = time.perf_counter() + 5
        db.set_progress_handler(lambda: time.perf_counter() > stop, 100000)
        try:
            db.execute(q).fetchall()
            t0 = time.perf_counter()
            want = [list(x) for x in db.execute(q)]
            ts = time.perf_counter() - t0
        except sqlite3.OperationalError as e:
            if "interrupted" not in str(e):
                print("sqlite3:", e, q)
            skipped += 1
            continue
        m.run(q)
        tm, got = m.run(q)[:2]
        total += 1
        order = (lambda x: x) if full or "group_concat" in q else (lambda x: sorted(x, key=lambda v: [(str(type(y)), repr(y)) if not isinstance(y, float) else ("f", "%.6g" % y) for y in v]))
        ok = isinstance(got, list) and len(got) == len(want) and ("group_concat" in q or " LIMIT" in q and not full or all(all(map(same, x, y)) for x, y in zip(order(got), order(want))))
        if not ok:
            wrong += 1
            if wrong < 6:
                print("WRONG %s\n  sqlite %s\n  minidb %s" % (q, str(want)[:200], str(got)[:200]))
        if tm * 1e3 > a.min:
            slow.append((tm / max(ts, 1e-6), tm * 1e3, ts * 1e3, q))
    slow.sort(reverse=True)
    for f, tm, ts, q in slow[:a.worst]:
        if f > 1:
            print("%7.1fx %9.2f ms, sqlite3 %9.2f | %s" % (f, tm, ts, q))
    print("%d queries (%d skipped), %d wrong, %d slower than sqlite3 by more than a half" % (total, skipped, wrong, sum(f > 1.5 for f, *_ in slow)))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
