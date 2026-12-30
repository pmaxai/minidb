#!/usr/bin/env python3
"""Joins of a large table with others that are grouped, a new process for each
query: the large table's rows pass by from the file while the others are looked
up for each (starjoin.c star_in_file), or are grouped before the join
(joingroups.c); or they are read into memory after all. GROUP BY columns and
expressions of each table, conditions on them, LEFT JOINs both ways, chains of
two tables, keys that are texts, NULL or of no row, WITHOUT ROWID tables, rows
changed after the indexes were stored, HAVING, ORDER BY … LIMIT, DISTINCT.
Against sqlite3; also a second and a third time in the same process.

  tools/probe_cold_star.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def setup(r):
    users, prods, orders = r.choice([60, 5000, 9000]), r.choice([40, 700, 6000]), r.choice([9000, 20000, 40000])
    text = r.random() < 0.3
    pk = (lambda i: f"'p{i:04d}'") if text else str
    norowid = r.random() < 0.4
    out = ["CREATE TABLE u(id INTEGER PRIMARY KEY, name TEXT, city TEXT, age INT)",
           f"CREATE TABLE p(pk {'TEXT PRIMARY KEY' if text else 'INTEGER PRIMARY KEY'}, title TEXT, cat TEXT, price REAL)",
           "CREATE TABLE o(id INTEGER PRIMARY KEY, uid INT, pk " + ("TEXT" if text else "INT") + ", at TEXT, qty INT, total REAL, note TEXT)",
           "CREATE TABLE i(oid INT, line INT, qty INT, amount REAL, PRIMARY KEY (oid, line))" + (" WITHOUT ROWID" if norowid else "")]

    def many(t, rows):
        for lo in range(0, len(rows), 2000): out.append(f"INSERT INTO {t} VALUES " + ", ".join(rows[lo:lo + 2000]))
    many("u", [f"({i * (1 if users > 60 else 3)}, 'user {i % 977}', '{r.choice(['Rome', 'Oslo', 'Kyiv', 'Bonn', 'Riga'])}', {r.choice(['NULL', r.randint(18, 70)])})" for i in range(1, users + 1)])
    many("p", [f"({pk(i)}, 'thing {i}', 'cat {i % 13}', {r.randint(1, 5000) / 100})" for i in range(1, prods + 1)])
    many("o", [f"({i}, {r.choice(['NULL'] + [r.randint(1, users + 9)] * 60)}, {pk(r.randint(1, prods + 3))}, '2024-{i % 12 + 1:02d}-{i % 28 + 1:02d}', {r.randint(0, 9)}, {r.randint(0, 9999) / 100}, '{'x' * r.randint(0, 40)}')" for i in range(1, orders + 1)])
    many("i", [f"({i}, {n}, {r.randint(1, 9)}, {r.randint(1, 999) / 10})" for i in range(1, orders + 1) for n in range(r.choice([0, 1, 1, 2, 3]))])
    out.append("CREATE TABLE z(uid INT, total REAL, tag TEXT)")
    for i in range(r.choice([0, 3, 60])): out.append(f"INSERT INTO z VALUES ({r.choice(['NULL'] + [r.randint(1, users)] * 9)}, {r.randint(0, 9999) / 100}, 't{i % 4}')")
    out += [x for x in ["CREATE INDEX o_u ON o(uid" + r.choice([")", ", at)"]), "CREATE INDEX o_p ON o(pk)", "CREATE INDEX u_city ON u(city)", "CREATE INDEX o_at ON o(at)"] if r.random() < 0.6]
    later = []
    if r.random() < 0.5:
        later = [f"INSERT INTO o VALUES ({orders + 5}, 3, {pk(2)}, '2025-01-01', 5, 1.5, 'new')", "UPDATE o SET uid = 6 WHERE id IN (5, 55, 555)", "DELETE FROM o WHERE id BETWEEN 70 AND 90", "DELETE FROM u WHERE id = 12", f"UPDATE p SET cat = 'cat x' WHERE pk = {pk(5)}"]
    return out, later, users, orders, pk


def of_children(r):
    """Each row of one table with counts and sums of its rows in the large one, none of them too."""
    d, f, on, key, more = r.choice([("u", "o", "o.uid = u.id", "u.id", ["u.name", "u.city"]), ("u", "o", "u.id = o.uid", "u.city", []), ("p", "o", "o.pk = p.pk", "p.pk", ["p.cat"]), ("p", "o", "o.pk = p.pk", "p.cat", []), ("o", "i", "i.oid = o.id", "o.id", ["o.at"]), ("o", "i", "i.oid = o.id", "o.at", [])])
    own = {"o": ["o.qty > 4", "o.at < '2024-07'", "o.total < 50 AND o.qty <> 3"], "i": ["i.qty > 3", "i.line = 0"]}[f]
    n, whole = ("i.qty", "i.line") if f == "i" else ("o.qty", "o.id")
    aggs = r.sample([f"count({whole})", "count(*)", f"sum({n})", f"max({n})", f"min({whole})", f"max({'i.amount' if f == 'i' else 'o.at'})", f"count({n}) * 2", f"coalesce(sum({n}), 0)"], r.choice([1, 2, 3]))
    if r.random() < 0.3: on += f" AND {r.choice(own)}"
    w = [] if r.random() < 0.6 else [r.choice([f"{key} IS NOT NULL", {"u": "u.age > 30", "p": "p.price > 10", "o": "o.qty > 4"}[d], own[0]])]
    keys = [key] + (more if r.random() < 0.5 else [])
    having = f" HAVING {r.choice([aggs[0] + ' > 1', f'count({whole}) = 0', key + ' IS NOT NULL'])}" if r.random() < 0.4 else ""
    order = r.choice(["1", f"{len(keys) + 1} DESC, 1", f"{len(keys) + 1}, 1"]) + r.choice(["", " LIMIT 10", " LIMIT 700"])
    return f"SELECT {', '.join(keys + aggs)} FROM {d} {r.choice(['LEFT JOIN', 'LEFT JOIN', 'JOIN'])} {f} ON {on}{' WHERE ' + ' AND '.join(w) if w else ''} GROUP BY {key}{having} ORDER BY {order}"


def few_partners(r):
    """The large table has many more keys than the other rows."""
    key = r.choice(["uid", "total"])
    group = r.choice(["o.qty", "o.at", "z.tag", f"o.{key}", "o.qty, z.tag"])
    aggs = r.sample(["count(*)", "sum(o.qty)", "max(o.at)", "min(o.id)", "sum(o.total)", "count(o.uid)"], r.choice([1, 2]))
    on = f"z.{key} = o.{key}" + r.choice(["", "", " AND z.tag <> 't1'"])
    return f"SELECT {group}, {', '.join(aggs)} FROM o {r.choice(['LEFT JOIN', 'LEFT JOIN', 'JOIN'])} z ON {on}{r.choice(['', '', ' WHERE o.qty > 1', ' WHERE z.tag IS NULL'])} GROUP BY {group} ORDER BY 1, 2 LIMIT {r.choice([10, 9000])}"


def rows_of(r, users, orders, pk):
    """The rows of a join as they are, all of them (in any order) or as many as a LIMIT wants; those without a partner."""
    if r.random() < 0.4:
        d, f, on, c = r.choice([("u", "o", "o.uid = u.id", ["o.id", "o.uid", "o.at"]), ("p", "o", "o.pk = p.pk", ["o.pk", "o.id"]), ("o", "i", "i.oid = o.id", ["i.oid", "i.qty"]), ("o", "u", "u.id = o.uid", ["u.name", "u.id"]), ("o", "p", "p.pk = o.pk", ["p.pk", "p.price"])])
        key = {"u": "u.id", "p": "p.pk", "o": "o.id"}[d]
        null = {"o.uid = u.id": "o.id", "o.pk = p.pk": "o.id", "i.oid = o.id": "i.oid", "u.id = o.uid": "u.id", "p.pk = o.pk": "p.pk"}[on]
        more = r.choice(["", f" AND {key} > {pk(9) if d == 'p' else 9}", f" AND coalesce({c[1]}, 1) = 1"])
        if r.random() < 0.3: on += f" AND {c[0]} IS NOT NULL"
        cols = [key] + r.sample(c + [f"coalesce({c[1]}, 'none')", f"{c[0]} IS NULL", f"{d}.rowid" if d != "i" else key], 2)
        return f"SELECT {', '.join(cols)} FROM {d} LEFT JOIN {f} ON {on} WHERE {null} IS NULL{more}", r.choice(["", "", " LIMIT 5", " LIMIT 300"])
    frm = r.choice(["o JOIN u ON u.id = o.uid", "u JOIN o ON u.id = o.uid", "o LEFT JOIN u ON u.id = o.uid", "o LEFT JOIN p ON p.pk = o.pk LEFT JOIN u ON u.id = o.uid", "o JOIN p ON o.pk = p.pk", "i JOIN o ON o.id = i.oid", "i JOIN o ON o.id = i.oid JOIN u ON u.id = o.uid", "u JOIN o ON o.uid = u.id JOIN i ON i.oid = o.id"])
    there = [t for t in "uopi" if f"{t} " in frm.split(" ON ")[0] or f"JOIN {t} " in frm]
    cols = {"u": ["u.name", "u.id", "u.age", "upper(u.city)"], "o": ["o.id", "o.at", "o.note", "o.total * 2"], "p": ["p.title", "p.price"], "i": ["i.oid", "i.line", "i.qty"]}
    conds = {"u": ["u.age > 30", "u.city = 'Rome'", "u.id < 40"], "o": ["o.qty > 7", "o.total < 20", f"o.id > {orders - 300}"], "p": ["p.price > 40", "p.cat = 'cat 3'"], "i": ["i.qty > 6", "i.line = 0"]}
    pick = [r.choice(cols[t]) for t in there for _ in range(r.choice([1, 2]))]
    w = [r.choice(conds[t]) for t in there if r.random() < 0.35]
    return f"SELECT {', '.join(pick)} FROM {frm}{' WHERE ' + ' AND '.join(w) if w else ''}", r.choice(["", "", " LIMIT 5", " LIMIT 40 OFFSET 3", " LIMIT 900"])


def query(r, users, orders, pk):
    if r.random() < 0.35: return of_children(r)
    if r.random() < 0.15: return few_partners(r)
    kind = r.randint(0, 5)
    ou, op, io = "o.uid = u.id", "o.pk = p.pk", "i.oid = o.id"
    left = r.random() < 0.3
    how = "LEFT JOIN" if left else "JOIN"
    if kind == 0: frm, on = r.choice([f"o {how} u ON {ou}", f"u {how} o ON {ou}", f"u JOIN o ON u.id = o.uid"]), "ou"
    elif kind == 1: frm, on = r.choice([f"o {how} p ON {op}", f"p {how} o ON {op}"]), "op"
    elif kind == 2: frm, on = r.choice([f"i JOIN o ON {io}", f"o {how} i ON {io}", f"o JOIN i ON {io}"]), "oi"
    elif kind == 3: frm, on = r.choice([f"o JOIN u ON {ou} JOIN p ON {op}", f"o {how} u ON {ou} {how} p ON {op}", f"u JOIN o ON {ou} JOIN p ON {op}"]), "oup"
    elif kind == 4: frm, on = r.choice([f"i JOIN o ON {io} {how} u ON {ou}", f"u JOIN o ON {ou} JOIN i ON {io}"]), "oui"
    else: frm, on = f"i JOIN o ON {io} JOIN p ON {op} JOIN u ON {ou}", "oupi"
    keys = {"o": ["o.at", "o.qty", "o.uid", "substr(o.at, 1, 7)", "o.id", "o.id % 7"], "u": ["u.id", "u.city", "u.age", "upper(u.city)", "u.name"], "p": ["p.pk", "p.cat", "p.cat || p.price", "p.title"], "i": ["i.oid", "i.line"]}
    nums = {"o": ["o.qty", "o.id", "o.total"], "u": ["u.age", "u.id"], "p": ["p.price", "length(p.title)"], "i": ["i.qty", "i.line", "i.amount"]}
    conds = {"o": ["o.qty > 4", "o.at < '2024-07'", f"o.id > {orders - r.choice([40, 4000])}", "o.total < 50", "o.note LIKE 'xxx%'", f"o.uid = {r.randint(1, 60)}"], "u": ["u.city = 'Rome'", "u.age > 30", f"u.id < {r.choice([30, 3000])}", "u.city IN ('Oslo', 'Bonn')"],
             "p": ["p.cat = 'cat 3'", "p.price > 10", f"p.pk = {pk(r.randint(1, 40))}"], "i": ["i.qty > 3", "i.line = 0", f"i.oid < {r.choice([50, 5000])}"]}
    group = [r.choice(keys[t]) for t in r.sample(on, min(len(on), r.choice([1, 1, 1, 2])))]
    aggs = r.sample(["count(*)"] * 2 + [f"{f}({r.choice(nums[t])})" for t in on for f in ("sum", "min", "max", "count", "avg")] + [f"count(DISTINCT {r.choice(keys[t])})" for t in on], r.choice([1, 2, 3]))
    where = [r.choice(conds[t]) for t in on if r.random() < 0.3]
    if left and r.random() < 0.3: where.append(r.choice([f"{r.choice(on)}.rowid IS NOT NULL" if "i" not in on else "o.id IS NOT NULL", r.choice(conds[on[-1]])]))
    w = " WHERE " + " AND ".join(where) if where else ""
    if r.random() < 0.12: return f"SELECT {', '.join(aggs)} FROM {frm}{w}"
    if r.random() < 0.12: return f"SELECT DISTINCT {', '.join(group)} FROM {frm}{w} ORDER BY {', '.join(str(x + 1) for x in range(len(group)))}"
    having = f" HAVING {r.choice(['count(*) > 2', aggs[0] + ' > 5', group[0] + ' IS NOT NULL'])}" if r.random() < 0.3 else ""
    all_ = ", ".join(str(x + 1) for x in range(len(group)))
    order = f" ORDER BY {r.choice([all_, all_, str(len(group) + 1) + ' DESC, ' + all_, str(len(group) + 1) + ', ' + all_])}"
    if r.random() < 0.4: order += f" LIMIT {r.choice([3, 20, 500])}{r.choice(['', '', ' OFFSET 2'])}"
    return f"SELECT {', '.join(group + aggs)} FROM {frm}{w} GROUP BY {', '.join(group)}{having}{order}"


def enough(got, all_, limit):
    """Rows of a LIMIT without ORDER BY: any of them, but as many as there are."""
    n, skip = ([int(x) for x in limit.replace(" LIMIT ", "").split(" OFFSET ")] + [0])[:2]
    left = {}
    for x in all_: left[repr(x)] = left.get(repr(x), 0) + 1
    for x in got:
        if left.get(repr(x), 0) < 1: return False
        left[repr(x)] -= 1
    return len(got) == max(0, min(n, len(all_) - skip))


def same(a, b):
    num = lambda x, y: x == y or (isinstance(x, (int, float)) and isinstance(y, (int, float)) and abs(x - y) < 1e-8 * (abs(x) + 1))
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
        sql, later, users, orders, pk = setup(r)
        lite = sqlite3.connect(":memory:")
        for s in sql + later: lite.execute(s)
        with tempfile.TemporaryDirectory() as tmp:
            db = os.path.join(tmp, "s.db")
            for part in (sql, later):
                if part: subprocess.run([a.bin, db], input=";\n".join(part) + ";\n", capture_output=True, text=True, check=True)
            for _ in range(a.queries):
                rows, limit = rows_of(r, users, orders, pk) if r.random() < 0.25 else (None, "")
                q = rows + limit if rows else query(r, users, orders, pk)
                want = [list(x) for x in lite.execute(rows or q)]
                out = subprocess.run([a.bin, "--json", db], input=(q + ";\n") * 3, capture_output=True, text=True).stdout.splitlines()
                for i, how in enumerate(("first", "second", "third")):
                    asked += 1
                    got = json.loads(out[i]) if i < len(out) else {"ok": False}
                    if got["ok"] and (enough(got["rows"], want, limit) if limit else same(sorted(got["rows"], key=repr), sorted(want, key=repr)) if rows else same(got["rows"], want)): continue
                    bad += 1
                    print(f"seed {a.seed} round {n}, {how}: {q}")
                    print("  minidb", str(got.get("rows", got))[:300])
                    print("  sqlite", str(want)[:300])
                    break
    print(f"{asked} queries, {bad} differ")
    sys.exit(bad > 0)


main()
