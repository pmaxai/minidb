#!/usr/bin/env python3
"""Correlated subqueries on tables that are still in the file, a new process for
each query: their rows for all keys are read at once and stay (coldhold.c),
where the rows around are known; aggregates, EXISTS, the first row in an order,
IN, joins and LEFT JOINs inside, several of them, under conditions that find few
or many rows by a key, an index or a pass; NULLs, keys as reals and texts, keys
that no row has, WITHOUT ROWID tables, rows changed after the index was stored,
LIMIT pages; and what an index's data alone tells: the different values of a
column, and whether it has one. Against sqlite3; also a second time in the same process.

  tools/probe_cold_subs.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def setup(r):
    users, orders = r.choice([300, 5000, 9000]), r.choice([5000, 20000, 60000])
    per = r.choice([1, 2, 4])
    text = r.random() < 0.25  # (keys that are texts)
    key = (lambda i: f"'k{i:05d}'") if text else str
    kind = "TEXT" if text else r.choice(["INT", "INTEGER", "REAL", ""])
    norowid = r.random() < 0.5
    out = [f"CREATE TABLE u(id INTEGER PRIMARY KEY, k {kind}, name TEXT, city TEXT)",
           f"CREATE TABLE o(id INTEGER PRIMARY KEY, uk {kind}, at TEXT, total REAL, state TEXT)",
           "CREATE TABLE i(oid INT, line INT, pid INT, qty INT, PRIMARY KEY (oid, line))" + (" WITHOUT ROWID" if norowid else ""),
           "CREATE TABLE p(id INTEGER PRIMARY KEY, title TEXT, price REAL)"]
    def many(t, rows):
        for lo in range(0, len(rows), 2000): out.append(f"INSERT INTO {t} VALUES " + ", ".join(rows[lo:lo + 2000]))
    many("u", [f"({i}, {'NULL' if r.random() < 0.01 else key(i)}, 'user {i}', '{r.choice(['Rome', 'Oslo', 'Kyiv', 'Bonn', 'Riga', 'Bern'])}')" for i in range(1, users + 1)])
    way = r.random() < 0.7
    many("o", [f"({i}, {'NULL' if r.random() < 0.01 else key(r.randint(1, users + 5))}, '2024-{(i if way else r.randint(1, orders)) * 12 // (orders + 1) + 1:02d}-{i % 28 + 1:02d} {i % 24:02d}:00', {r.randint(0, 9999) / 100}, '{r.choice(['open', 'paid', 'sent'])}')" for i in range(1, orders + 1)])
    lines = [(i, n) for i in range(1, orders + 1) for n in range(r.randint(0, per * 2))]
    if r.random() < 0.3: r.shuffle(lines)
    many("i", [f"({a}, {b}, {r.randint(1, 6000)}, {r.randint(1, 9)})" for a, b in lines])
    many("p", [f"({i}, 'thing {i % 977}', {r.randint(1, 5000) / 100})" for i in range(1, 6001)])
    out += ["CREATE INDEX o_uk ON o(uk" + r.choice([")", ", at)"])]
    if r.random() < 0.5: out.append("CREATE INDEX i_pid ON i(pid)")
    if r.random() < 0.3: out.append("CREATE UNIQUE INDEX u_k ON u(k)")
    later = []
    if r.random() < 0.6:  # (after the indexes were stored)
        later = [f"INSERT INTO o VALUES ({orders + 7}, {key(3)}, '2025-01-01', 5, 'open'), ({orders + 8}, {key(4)}, NULL, NULL, 'paid')", f"INSERT INTO i VALUES ({orders + 7}, 0, 5, 3), (17, 90, 6, 4)",
                 f"UPDATE o SET uk = {key(5)} WHERE id IN (9, 99, 999)", "DELETE FROM i WHERE oid IN (5, 50, 500)", f"UPDATE i SET oid = 40 WHERE oid = 41 AND line = 0 AND NOT EXISTS (SELECT 1 FROM i x WHERE x.oid = 40 AND x.line = 0)"]
    return out, later, users, orders, text


def values_of(r, users, orders, text):
    """The different values of a column, which an index in the file has: DISTINCT, GROUP BY, count(DISTINCT), IN (SELECT …) of few and many rows."""
    key = (lambda i: f"'k{i:05d}'") if text else str
    t, c = r.choice([("o", "uk"), ("o", "uk"), ("i", "pid"), ("i", "oid"), ("i", "qty"), ("u", "k"), ("p", "id"), ("o", "id"), ("o", "at")])
    own = r.choice(["", "", "", f" WHERE {c} IS NOT NULL", f" WHERE {c} > {key(r.randint(1, 300))}", f" WHERE {c} <> {key(3)} AND {c} IS NOT 7", " WHERE rowid > 40" if t != "i" else f" WHERE {c} < {key(40)}"])
    kind = r.randint(0, 11)
    if kind == 10: return f"SELECT {r.choice([c, 'length(' + c + ')', c + ' IS NULL', c + ' || 1'])} AS x, count(*) AS n{r.choice(['', f', max({c})', f', count({c}), count(DISTINCT {c})', f', count({c} IS NULL)'])} FROM {t}{own} GROUP BY 1{r.choice(['', ' HAVING count(*) > 2', ' HAVING n < 3'])} ORDER BY {r.choice(['n DESC, 1', '1', 'n, x'])}{r.choice(['', ' LIMIT 20'])}"
    if kind == 11: return f"SELECT count(*), count({c}), min({c}), count(DISTINCT {c}) FROM {t}{own}" if r.random() < 0.5 else f"SELECT {c} FROM {t}{own} {r.choice(['EXCEPT', 'INTERSECT', 'UNION'])} SELECT {r.choice(['uk FROM o', 'pid FROM i', 'k FROM u WHERE id > 40', 'qty FROM i'])} ORDER BY 1{r.choice(['', ' LIMIT 9'])}"
    if kind == 0: return f"SELECT DISTINCT {c} FROM {t}{own} ORDER BY 1"
    if kind == 1: return f"SELECT DISTINCT {c}, {c} IS NULL FROM {t}{own} ORDER BY {c} DESC LIMIT 20"
    if kind == 2: return f"SELECT count(DISTINCT {c}), min({c}), max({c}), {r.choice([f'sum(DISTINCT length({c}))', f'count(DISTINCT {c} || 1)', 'count(*)', f'count({c})', f'max(DISTINCT {c}) IS NULL', '5'])} FROM {t}{own}"
    if kind == 3: return f"SELECT {c}, {r.choice(['1', 'count(*)', f'max({c})', f'count(DISTINCT {c})', f'count({c})'])} FROM {t}{own} GROUP BY {c}{r.choice(['', f' HAVING {c} > {key(9)}', ' HAVING count(*) > 2'])} ORDER BY 1"
    if kind == 4: return f"SELECT count(*), count(x) FROM (SELECT DISTINCT {c} AS x FROM {t}{own})"
    a, n = r.randint(1, orders), r.choice([1, 3, 30, 700, 4000])
    frm, x, some = r.choice([("o", "o.uk", f"o.id BETWEEN {a} AND {a + n}"), ("o", "o.id", f"o.id BETWEEN {a} AND {a + n}"), ("o", "o.id", f"o.uk = {key(r.randint(1, 60))}"), ("u", "u.k", f"u.id <= {n}"), ("u", "u.id", f"u.k = {key(7)}"),
                             ("u", "u.id", "u.city = 'Rome'"), ("p", "p.id", f"p.id > {6000 - n}"), ("p", "p.id", "1"), ("i", "i.pid", f"i.oid = {a}"), ("i", "i.oid + 1", f"i.pid = {a % 6000}"), ("u", "u.k", "1"), ("o JOIN u ON u.k = o.uk", "o.id", f"u.id < {n}")])
    test = f"{x} {r.choice(['IN', 'IN', 'NOT IN'])} (SELECT {c} FROM {t}{own})"
    if r.random() < 0.3: test = f"{r.choice(['', 'NOT '])}EXISTS (SELECT 1 FROM {t} z WHERE z.{c} = {x})"
    me = x.split(".")[0]
    if r.random() < 0.3: return f"SELECT {x}, {test} FROM {frm} WHERE {some} ORDER BY {me}.{'oid, i.line' if me == 'i' else 'id'} LIMIT 200"
    return f"SELECT {r.choice(['count(*)', f'min({x}), max({x}), count(*)'])} FROM {frm} WHERE {some} AND {test}"


def query(r, users, orders, text):
    if r.random() < 0.3: return values_of(r, users, orders, text)
    key = (lambda i: f"'k{i:05d}'") if text else str
    of_order = ["(SELECT sum(i.qty) FROM i WHERE i.oid = o.id)", "(SELECT count(*) FROM i WHERE i.oid = o.id)", "(SELECT count(*) FROM i WHERE i.oid = o.id AND i.qty > 4)", "(SELECT max(i.qty) - min(i.line) FROM i WHERE o.id = i.oid)",
                "(SELECT i.pid FROM i WHERE i.oid = o.id ORDER BY i.qty DESC, i.line LIMIT 1)", "(SELECT i.pid FROM i WHERE i.oid = o.id ORDER BY i.line LIMIT 1 OFFSET 1)", "EXISTS (SELECT 1 FROM i WHERE i.oid = o.id AND i.qty = 9)",
                "NOT EXISTS (SELECT 1 FROM i WHERE i.oid = o.id)", "7 IN (SELECT i.qty FROM i WHERE i.oid = o.id)", "(SELECT u.name FROM u WHERE u.k = o.uk)", "(SELECT u.city || o.state FROM u WHERE u.k = o.uk AND u.id > 5)",
                "(SELECT round(sum(i.qty * p.price), 2) FROM i JOIN p ON p.id = i.pid WHERE i.oid = o.id)", "(SELECT count(p.id) + count(*) FROM i LEFT JOIN p ON p.id = i.pid AND p.price > 25 WHERE i.oid = o.id)",
                "(SELECT count(*) FROM p, i WHERE i.oid = o.id AND i.pid = p.id AND p.title < 'thing 5')", "(SELECT group_concat(q, '+') FROM (SELECT i.qty AS q FROM i WHERE i.oid = o.id ORDER BY i.line))",
                "(SELECT count(*) FROM o x WHERE x.uk = o.uk AND x.id < o.id)", "(SELECT count(DISTINCT i.qty) FROM i WHERE i.oid = o.id HAVING count(*) > 1)", "(SELECT sum(i.qty) FROM i WHERE i.oid = o.id GROUP BY i.pid ORDER BY 1 DESC LIMIT 1)",
                "(SELECT count(*) FROM i JOIN o x ON x.id = i.oid WHERE i.oid = o.id AND x.total > 50)", "(SELECT total(i.qty) FROM i WHERE i.oid = o.id + 1)", "(SELECT count(*) FROM i LEFT JOIN o x ON x.id = i.pid WHERE i.oid = o.id AND x.id IS NULL)"]
    of_user = ["(SELECT count(*) FROM o WHERE o.uk = u.k)", "(SELECT max(o.at) FROM o WHERE o.uk = u.k)", "(SELECT o.total FROM o WHERE o.uk = u.k ORDER BY o.at DESC, o.id DESC LIMIT 1)", "(SELECT sum(o.total) FROM o WHERE o.uk = u.k AND o.state = 'paid')",
               "EXISTS (SELECT 1 FROM o WHERE o.uk = u.k AND o.total > 90)", "NOT EXISTS (SELECT 1 FROM o WHERE u.k = o.uk)", "(SELECT count(*) FROM o JOIN i ON i.oid = o.id WHERE o.uk = u.k)", "(SELECT sum(i.qty) FROM o LEFT JOIN i ON i.oid = o.id AND i.qty > 3 WHERE o.uk = u.k)",
               "(SELECT count(*) FROM o WHERE o.uk = u.k AND EXISTS (SELECT 1 FROM i WHERE i.oid = o.id AND i.qty > 8))", "'open' IN (SELECT o.state FROM o WHERE o.uk = u.k)", "(SELECT count(*) FROM o WHERE o.id = u.k)" if not text else "(SELECT min(o.at) FROM o WHERE o.uk = u.k)"]
    n, a = r.choice([30, 100, 700, 4000]), r.randint(1, orders)
    some_o = [f"o.id BETWEEN {a} AND {a + n}", f"o.id > {orders - n}", f"o.at > '2024-12-{r.randint(1, 28):02d}'", "o.at < '2024-01-05'", f"o.uk = {key(r.randint(1, 60))}", f"o.id % {r.choice([31, 211])} = 3", "o.total > 99", "o.state = 'open'", f"o.id IN ({', '.join(str(r.randint(1, orders)) for _ in range(r.choice([5, 60])))})"]
    some_u = [f"u.id BETWEEN {a % users + 1} AND {a % users + n}", "u.city = 'Rome'", f"u.k = {key(7)}", "u.name LIKE 'user 1%'", f"u.id <= {n}", "u.k IS NULL OR u.id < 90"]
    shape = r.randint(0, 9)
    subs, some = (of_order, some_o) if shape < 6 or shape == 9 else (of_user, some_u)
    frm, me = ("o", "o") if shape < 6 else ("u", "u")
    pick = r.sample(subs, r.choice([1, 1, 2, 3]))
    if r.random() < 0.3: pick = [p.replace("= o.id", "= o.rowid").replace("o.id =", "o.rowid =") for p in pick]
    w = r.sample(some, r.choice([0, 1, 1, 1, 2]))
    if r.random() < 0.35:
        s = pick[-1]
        w.append(s if s.startswith(("EXISTS", "NOT", "7 ", "'open'")) else f"{s} {r.choice(['> 3', 'IS NOT NULL', '= 0', '< 2'])}")
    if shape == 9:
        frm = r.choice(["o JOIN u ON u.k = o.uk", "u JOIN o ON o.uk = u.k"])
        w += r.sample(["u.city = 'Oslo'", f"u.id < {n // 10 + 3}"], 1)
    cols = f"{me}.id, " + ", ".join(pick)
    if r.random() < 0.15: cols = ", ".join(f"count({p})" for p in pick)
    order = "" if cols.startswith("count") else f" ORDER BY {r.choice([me + '.id', me + '.id', me + '.id DESC', '2, 1', '2 DESC, 1', ('o.at, o.id' if me == 'o' else 'u.name')])}"
    if order and shape == 9: order += ", o.id"
    if order and r.random() < 0.4: order += f" LIMIT {r.choice([10, 60, 400])}{r.choice(['', ' OFFSET 20'])}"
    return f"SELECT {cols} FROM {frm}{' WHERE ' + ' AND '.join('(' + x + ')' for x in w) if w else ''}{order}"


def same(a, b):
    num = lambda x, y: x == y or (isinstance(x, (int, float)) and isinstance(y, (int, float)) and abs(x - y) < 1e-9 * (abs(x) + 1))
    return len(a) == len(b) and all(len(x) == len(y) and all(num(p, q) for p, q in zip(x, y)) for x, y in zip(a, b))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--queries", type=int, default=60)
    a = ap.parse_args()
    if a.bin.endswith("cold_shell.py"): a.bin = os.environ.get("MINIDB_BIN") or "./minidb"
    asked = bad = 0
    for n in range(a.rounds):
        r = random.Random(a.seed * 1000 + n)
        sql, later, users, orders, text = setup(r)
        lite = sqlite3.connect(":memory:")
        for s in sql + later: lite.execute(s)
        with tempfile.TemporaryDirectory() as tmp:
            db = os.path.join(tmp, "s.db")
            for part in (sql, later):
                if part: subprocess.run([a.bin, db], input=";\n".join(part) + ";\n", capture_output=True, text=True, check=True)
            for _ in range(a.queries):
                q = query(r, users, orders, text)
                want = [list(x) for x in lite.execute(q)]
                out = subprocess.run([a.bin, "--json", db], input=q + ";\n" + q + " ;\n", capture_output=True, text=True).stdout.splitlines()
                for i, how in enumerate(("first", "second")):
                    asked += 1
                    got = json.loads(out[i]) if i < len(out) else {"ok": False}
                    if got["ok"] and same(got["rows"], want): continue
                    bad += 1
                    print(f"seed {a.seed} round {n}, {how}: {q}")
                    print("  minidb", str(got.get("rows", got))[:300])
                    print("  sqlite", str(want)[:300])
                    break
    print(f"{asked} queries, {bad} differ")
    sys.exit(bad > 0)


main()
