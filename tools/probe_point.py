#!/usr/bin/env python3
"""First-statement point lookups on a database file (exec.c point_select:
`SELECT … FROM t WHERE <rowid / INTEGER PRIMARY KEY> = n` answered from
one B-tree descent before any table is read) must print exactly what the
same query prints after a full load. Random tables (INTEGER PRIMARY KEY or
rowid, long texts in overflow pages, NULLs, vectors, an fts5 table, a
branch), random point queries with extra WHERE terms, aliases, errors.
Usage: tools/probe_point.py [N] [BIN] [SEED]"""
import os
import random
import subprocess
import sys
import tempfile

N = int(sys.argv[1]) if len(sys.argv) > 1 else 200
BIN = sys.argv[2] if len(sys.argv) > 2 else "./minidb"
random.seed(int(sys.argv[3]) if len(sys.argv) > 3 else 1)
work = tempfile.mkdtemp(prefix="probe_point_")
db = os.path.join(work, "p.db")
setup = ["CREATE TABLE a (id INTEGER PRIMARY KEY, s TEXT, r REAL, v VECTOR(3));",
         "CREATE TABLE b (x, y TEXT DEFAULT 'd', z AS (x * 2));",
         "CREATE VIRTUAL TABLE f USING fts5(body);"]
for i in range(1, 400):
    s = "NULL" if i % 17 == 0 else "'" + ("w%d " % i) * random.choice([1, 3, 900]) + "'"
    setup.append(f"INSERT INTO a VALUES ({i * 3}, {s}, {i / 3}, '[{i}, 1, 2]');")
for i in range(300):
    setup.append(f"INSERT INTO b (rowid, x) VALUES ({random.randint(1, 100000)}, {random.randint(-5, 5)}) ;"
                 .replace(") ;", ");"))
setup.append("INSERT OR IGNORE INTO b (rowid, x) VALUES (7, 7);")
setup.append("INSERT INTO f (rowid, body) VALUES (3, 'alpha beta'), (9, 'gamma');")
setup.append("DELETE FROM a WHERE id % 7 = 0;")
setup += ["CREATE BRANCH dev;", "USE BRANCH dev;", "UPDATE a SET s = 'on dev' WHERE id < 100;",
          "DELETE FROM b WHERE x > 0;", "USE BRANCH main;"]
out = subprocess.run([BIN, db, "--json"], input="\n".join(setup) + "\n", capture_output=True, text=True)
if '"ok": false' in out.stdout and "UNIQUE" not in out.stdout:
    sys.exit("setup failed: " + out.stdout[-400:])
QS = ["SELECT * FROM a WHERE id = {k};", "SELECT s, length(s) FROM a WHERE id = {k} AND r > 10;",
      "SELECT t.id, t.v FROM a t WHERE t.id = {k};", "SELECT rowid, * FROM b WHERE rowid = {k};",
      "SELECT z, y FROM b WHERE {k} = rowid;", "SELECT count(*), max(x) FROM b WHERE oid = {k};",
      "SELECT nosuch FROM a WHERE id = {k};", "SELECT * FROM f WHERE rowid = {k};",
      "SELECT x FROM b WHERE _rowid_ = {k} ORDER BY x LIMIT 1;", "SELECT * FROM a WHERE id = {k} AND s IS NULL;",
      "SELECT vec_distance_l2(v, '[0, 1, 2]') FROM a WHERE id = {k};"]
bad = 0
for _ in range(N):
    q = random.choice(QS).format(k=random.choice([random.randint(-3, 1300), 7, 51, 3]))
    point = subprocess.run([BIN, db, "--json"], input=q + "\n", capture_output=True, text=True).stdout
    full = subprocess.run([BIN, db, "--json"], input="SELECT 1 FROM b LIMIT 0;\n" + q + "\n", capture_output=True,
                          text=True).stdout.split("\n", 1)[1]
    norm = lambda s: s.replace('"line": 2', '"line": 1')
    if norm(point) != norm(full):
        bad += 1
        if bad < 4:
            print("DIFF", q, "\n  point:", point[:300], "\n  full: ", full[:300])
for fn in os.listdir(work):
    os.remove(os.path.join(work, fn))
os.rmdir(work)
print(f"{N} queries, {bad} differ")
sys.exit(1 if bad else 0)
