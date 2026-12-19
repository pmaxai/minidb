#!/usr/bin/env python3
"""Join row order probe (two and three tables) against Python's sqlite3: without
ORDER BY, rows come in the order of the loops SQLite's planner picks (it
puts inside the table the other can look up by rowid or an index; a local
WHERE term makes a table a cheaper outer loop). minidb's access_plan_order
imitates that for inner joins of up to four tables (and two-table LEFT
JOINs that WHERE reduces to inner joins); outputs compared in order (a
difference is a different loop order or tie order, not wrong rows: the
summary also counts queries whose sorted rows differ, which must be 0).
Usage: tools/probe_join_order.py [SEED] [BIN]"""
import json
import random
import sqlite3
import subprocess
import sys

random.seed(int(sys.argv[1]) if len(sys.argv) > 1 else 1)
binary = sys.argv[2] if len(sys.argv) > 2 else "./minidb"
stmts = []
for case in range(40):
    a, b = f"a{case}", f"b{case}"
    ipk_a, ipk_b = random.random() < 0.7, random.random() < 0.5
    stmts.append(f"CREATE TABLE {a} (id INTEGER{' PRIMARY KEY' if ipk_a else ''}, x INTEGER, s TEXT);")
    stmts.append(f"CREATE TABLE {b} (id INTEGER{' PRIMARY KEY' if ipk_b else ''}, aid INTEGER, y INTEGER);")
    na, nb = random.randint(3, 40), random.randint(3, 60)
    stmts.append(f"INSERT INTO {a} VALUES " + ",".join(
        f"({i}, {random.randint(0, 5)}, 's{random.randint(0, 3)}')" for i in range(1, na + 1)) + ";")
    stmts.append(f"INSERT INTO {b} VALUES " + ",".join(
        f"({i}, {random.randint(1, na)}, {random.randint(0, 9)})" for i in range(1, nb + 1)) + ";")
    c = f"c{case}"
    ipk_c = random.random() < 0.6
    stmts.append(f"CREATE TABLE {c} (id INTEGER{' PRIMARY KEY' if ipk_c else ''}, bid INTEGER, z INTEGER);")
    nc = random.randint(3, 30)
    stmts.append(f"INSERT INTO {c} VALUES " + ",".join(
        f"({i}, {random.randint(1, nb)}, {random.randint(0, 4)})" for i in range(1, nc + 1)) + ";")
    if random.random() < 0.4:
        stmts.append(f"CREATE INDEX {b}_aid ON {b}(aid);")
    if random.random() < 0.3:
        stmts.append(f"CREATE INDEX {a}_x ON {a}(x);")
    for _ in range(6):
        where = random.choice(["", "", f" WHERE {a}.s = 's1'", f" WHERE {b}.y > 4", f" WHERE {a}.x = 2",
                               f" WHERE {a}.id = 3", f" WHERE {b}.y = 1", f" WHERE {a}.x IN (3, 1)",
                               f" WHERE {a}.id IN (5, 2, 9)"])
        q = random.choice([
            f"SELECT {a}.id, {b}.id FROM {a} JOIN {b} ON {b}.aid = {a}.id{where};",
            f"SELECT {a}.id, {b}.id FROM {b} JOIN {a} ON {b}.aid = {a}.id{where};",
            f"SELECT {a}.id, {b}.id FROM {a}, {b} WHERE {b}.aid = {a}.id" + where.replace(" WHERE", " AND") + ";",
            f"SELECT {a}.s, group_concat({b}.id) FROM {a} JOIN {b} ON {b}.aid = {a}.id{where} GROUP BY {a}.s;",
            f"SELECT {a}.id, {b}.y FROM {a} JOIN {b} ON {b}.aid = {a}.id{where} LIMIT 3;",
            f"SELECT {a}.id, {b}.id FROM {a} LEFT JOIN {b} ON {b}.aid = {a}.id{where};",
            f"SELECT {a}.id, {b}.id FROM {a} LEFT JOIN {b} ON {b}.aid = {a}.id WHERE {b}.y <> 3;",
            f"SELECT {a}.id, {b}.id, {c}.id FROM {a} JOIN {b} ON {b}.aid = {a}.id JOIN {c} ON {c}.bid = {b}.id{where};",
            f"SELECT {a}.id, {b}.id, {c}.id FROM {c} JOIN {b} ON {c}.bid = {b}.id JOIN {a} ON {b}.aid = {a}.id{where};",
            f"SELECT {a}.s, count(*) FROM {a}, {b}, {c} WHERE {b}.aid = {a}.id AND {c}.bid = {b}.id GROUP BY {a}.s;",
        ])
        stmts.append(q)
out = subprocess.run([binary, "--json"], input="\n".join(stmts), capture_output=True, text=True).stdout.strip().split("\n")
db = sqlite3.connect(":memory:")
order_bad = rows_bad = queries = 0
for st, line in zip(stmts, out):
    m = json.loads(line)
    got = [list(r) for r in db.execute(st).fetchall()]
    if not st.startswith("SELECT"):
        continue
    queries += 1
    if not m.get("ok"):
        rows_bad += 1
        print("ERR", st, m)
        continue
    if m["rows"] != got:
        order_bad += 1
        if sorted(map(repr, m["rows"])) != sorted(map(repr, got)) and "LIMIT" not in st and "group_concat" not in st:
            rows_bad += 1
            print("ROWS DIFF", st, got[:6], m["rows"][:6])
print(f"queries {queries}, order differs {order_bad}, rows differ {rows_bad}")
sys.exit(1 if rows_bad else 0)
