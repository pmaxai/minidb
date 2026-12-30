#!/usr/bin/env python3
"""The first rows in the order of a column that no index has, `ORDER BY
placed_at DESC LIMIT 20`: dates as texts or numbers, reals, rising with the
rowid, falling or in no order, some NULL, some equal; the page before some date; alone, with subqueries in
the result, of joins, grouped by the rows; conditions on each of the tables;
pages of 1 to 1,500 rows (laterows.c, lead.c, topkeys.c, cold_stream.c
cut_by_last). In one process and in a new one for each query. Against sqlite3;
rows that ORDER BY leaves equal at the end of a page are compared by their keys.

  tools/probe_newest.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def setup(r, rows):
    way = r.choice(["up", "up", "up", "down", "mixed", "steps"])
    kind = r.choice(["text", "text", "int", "real"])
    users = max(20, rows // r.choice([8, 40]))
    nulls = r.choice([0, 0, 0.02])

    def at(i):
        if r.random() < nulls: return "NULL"
        n = i if way == "up" else rows - i if way == "down" else r.randint(1, rows * 2) if way == "mixed" else i // 50
        if kind == "int": return str(1700000000 + n * 60)
        if kind == "real": return "%.2f" % (n * 1.5)
        return "'2024-%02d-%02d %02d:%02d'" % (n // 40320 % 12 + 1, n // 1440 % 28 + 1, n // 60 % 24, n % 60)
    out = [f"CREATE TABLE u(id INTEGER PRIMARY KEY, name TEXT, city TEXT, vip INT)",
           "INSERT INTO u VALUES " + ", ".join(f"({i}, 'user {i * 7 % users}', '{r.choice(['Rome', 'Oslo', 'Kyiv', 'Bonn'])}', {int(r.random() < 0.05)})" for i in range(1, users + 1)),
           f"CREATE TABLE o(id INTEGER PRIMARY KEY, uid INT, at {dict(text='TEXT', int='INT', real='REAL')[kind]}, state TEXT, total REAL, note TEXT)",
           "CREATE TABLE i(oid INT, line INT, qty INT, PRIMARY KEY (oid, line)) WITHOUT ROWID"]
    for lo in range(1, rows + 1, 1000):
        ids = range(lo, min(lo + 1000, rows + 1))
        out.append("INSERT INTO o VALUES " + ", ".join(f"({i}, {r.randint(1, users + 2)}, {at(i)}, '{r.choice(['open', 'paid', 'sent'])}', {r.randint(0, 9999) / 100}, {'NULL' if r.random() < 0.9 else chr(39) + 'gift ' + str(i) + chr(39)})" for i in ids))
        out.append("INSERT INTO i VALUES " + ", ".join(f"({i}, {n}, {r.randint(1, 9)})" for i in ids for n in range(r.randint(0, 3))) + ", (-%d, 0, 1)" % lo)
    if r.random() < 0.6: out.append("CREATE INDEX o_uid ON o(uid)")
    if r.random() < 0.2: out.append("CREATE INDEX o_state ON o(state)")
    return out, at


def query(r, rows, at):
    """The SQL, and how many of the result's first columns are the order's keys."""
    key = r.choice(["o.at", "o.at", "o.at", "o.at", "o.total"])
    down = r.choice([" DESC", " DESC", " DESC", "", " DESC NULLS FIRST", " NULLS LAST"])
    ties = r.choice(["", ", o.id", ", o.id DESC", ", o.total, o.id"])
    page = r.choice([1, 5, 20, 20, 50, 300, 1500])
    lim = f"LIMIT {page}{r.choice(['', '', ' OFFSET ' + str(r.choice([1, 40, 1100]))])}"
    subs = ["(SELECT count(*) FROM i WHERE i.oid = o.id)", "(SELECT name FROM u u2 WHERE u2.id = o.uid)", "(SELECT sum(qty) FROM i WHERE oid = o.id AND line > 0)", "EXISTS (SELECT 1 FROM i WHERE i.oid = o.id)",
            "(SELECT max(o2.at) FROM o o2 WHERE o2.uid = o.uid AND o2.id < o.id)"]
    own = ["o.state = 'paid'", "o.state <> 'open'", "o.note IS NOT NULL", "o.total > 50", "o.id > %d" % r.randint(1, rows), "o.uid = 3", "o.note LIKE '%gift%'", "o.total > (SELECT avg(total) FROM o)", "o.uid IN (SELECT id FROM u WHERE vip = 1)",
           "EXISTS (SELECT 1 FROM i WHERE i.oid = o.id AND i.qty > 6)", "o.at IS NOT NULL"]
    page_at = at(r.randint(1, rows))
    if page_at != "NULL": own += [f"o.at < {page_at}", f"(o.at, o.id) < ({page_at}, {r.randint(1, rows)})", f"o.at <= {page_at}"]
    other = ["u.city = 'Rome'", "u.vip = 1", "u.name LIKE 'user 1%'", "u.id < 10", "u.city <> 'Oslo'"]
    shape = r.randint(0, 9)
    w = [x for x in own if r.random() < 0.1]
    if shape < 4:
        cols = r.choice(["o.*", "o.id, o.state", "o.id, " + r.choice(subs), "o.id, " + r.choice(subs) + ", " + r.choice(subs)])
        frm = "o"
        group = ""
    else:
        frm = r.choice(["o JOIN u ON u.id = o.uid", "o LEFT JOIN u ON u.id = o.uid", "u JOIN o ON o.uid = u.id", "o, u"])
        w += ["u.id = o.uid"] if frm == "o, u" else []
        w += [x for x in other if r.random() < 0.2]
        cols, group = r.choice(["o.id, u.name", "o.id, u.*", "o.id, u.city, " + r.choice(subs)]), ""
        if shape > 6:
            frm += r.choice([" LEFT JOIN i ON i.oid = o.id", " JOIN i ON i.oid = o.id"])
            cols = r.choice(["o.id, u.name, count(i.line)", "o.id, sum(i.qty)", "o.id, count(*), max(i.line)"])
            group = " GROUP BY o.id" + r.choice(["", "", " HAVING count(*) > 1", " HAVING sum(i.qty) > 5"])
        elif shape == 6:
            frm += " JOIN i ON i.oid = o.id"
            cols, ties = "o.id, i.line, i.qty", ties + (", o.id, i.line" if "o.id" not in ties else ", i.line")
    alias = r.random() < 0.2
    sql = f"SELECT {key}{' AS k' if alias else ''}, {cols} FROM {frm}{' WHERE ' + ' AND '.join(w) if w else ''}{group} ORDER BY {'k' if alias else key}{down}{ties} {lim}"
    return sql, "o.id" in ties


def same(a, b, whole):
    if len(a) != len(b): return False
    num = lambda x, y: x == y or (isinstance(x, (int, float)) and isinstance(y, (int, float)) and abs(x - y) < 1e-9 * (abs(x) + 1))
    eq = lambda x, y: len(x) == len(y) and all(num(p, q) for p, q in zip(x, y))
    if whole: return all(eq(x, y) for x, y in zip(a, b))
    if not all(num(x[0], y[0]) for x, y in zip(a, b)): return False
    last = a[-1][0] if a else None  # (which of the rows equal to the last one, is free; the others in any order)
    first = a[0][0] if a else None
    rest = lambda t: sorted((repr([float(v) if isinstance(v, int) else v for v in x]) for x in t if x[0] != last and x[0] != first))
    return rest(a) == rest(b)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    if a.bin.endswith("cold_shell.py"): a.bin = os.environ.get("MINIDB_BIN") or "./minidb"
    asked = bad = 0
    for n in range(a.rounds):
        r = random.Random(a.seed * 1000 + n)
        rows = a.rows or r.choice([600, 5000, 12000, 60000])
        sql, at = setup(r, rows)
        lite = sqlite3.connect(":memory:")
        for s in sql: lite.execute(s)
        qs = [query(r, rows, at) for _ in range(a.queries)]
        with tempfile.TemporaryDirectory() as tmp:
            db = os.path.join(tmp, "n.db")
            subprocess.run([a.bin, db], input=";\n".join(sql) + ";\n", capture_output=True, text=True, check=True)
            warm = subprocess.run([a.bin, "--json", db], input=";\n".join(q for q, _ in qs) + ";\n", capture_output=True, text=True).stdout.splitlines()
            for i, (q, whole) in enumerate(qs):
                want = [list(x) for x in lite.execute(q)]
                fresh = subprocess.run([a.bin, "--json", db], input=q + ";\n", capture_output=True, text=True).stdout
                for how, text in (("in one process", warm[i] if i < len(warm) else ""), ("in a new process", fresh)):
                    asked += 1
                    got = json.loads(text) if text else {"ok": False}
                    if got["ok"] and same(got["rows"], want, whole): continue
                    bad += 1
                    print(f"seed {a.seed} round {n} ({rows} rows), {how}: {q}")
                    print("  minidb", str(got.get("rows", got))[:300])
                    print("  sqlite", str(want)[:300])
    print(f"{asked} queries, {bad} differ")
    sys.exit(bad > 0)


main()
