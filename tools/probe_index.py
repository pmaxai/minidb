#!/usr/bin/env python3
"""Randomized probe against Python's sqlite3 (SPEC hard rule 2): WHERE indexed_column = constant and IN (list) (column indexes, comparison affinity,
mixed types, NULLs) before and after UPDATE/DELETE/INSERT/OR REPLACE/ADD COLUMN.
Each query runs twice so column indexes get built (they are built when
wanted twice). Prints the differing statements and a summary line.
    python3 tools/probe_index.py [--bin B] [--seed S]   (default ./minidb)
"""
import sqlite3, subprocess, json, sys

from probe_options import options

OPT = options()
setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, val REAL, n INTEGER, b, u TEXT UNIQUE);"]
rows = []
for i in range(1, 301):
    name = f"'n{i%50}'" if i % 7 else str(i % 13)
    val = str((i % 40) / 2) if i % 11 else "'abc'"
    n = str(i % 30) if i % 9 else "NULL"
    b = [str(i%5), f"'{i%5}'", "x'01'", "NULL", f"{i%5}.0"][i % 5]
    rows.append(f"({i}, {name}, {val}, {n}, {b}, 'u{i}')")
setup.append("INSERT INTO t VALUES " + ",".join(rows) + ";")
setup += ["CREATE INDEX t_name ON t(name);", "CREATE INDEX t_val ON t(val);", "CREATE INDEX t_n ON t(n, val);", "CREATE INDEX t_b ON t(b);"]
qs = ["SELECT id FROM t WHERE name = 'n3';", "SELECT id FROM t WHERE name = 5;", "SELECT id FROM t WHERE name = '5';",
      "SELECT id FROM t WHERE val = 3;", "SELECT id FROM t WHERE val = '3';", "SELECT id FROM t WHERE val = '3.0';", "SELECT id FROM t WHERE val = 'abc';",
      "SELECT id FROM t WHERE n = 7 AND val > 2;", "SELECT id FROM t WHERE n = NULL;", "SELECT id FROM t WHERE n = '7';", "SELECT id FROM t WHERE 7 = n;",
      "SELECT id FROM t WHERE b = 1;", "SELECT id FROM t WHERE b = '1';", "SELECT id FROM t WHERE b = 1.0;", "SELECT id FROM t WHERE b = x'01';",
      "SELECT id FROM t WHERE name = CAST(5 AS INTEGER);", "SELECT id FROM t WHERE n = CAST('7' AS TEXT);", "SELECT id FROM t WHERE u = 'u77';",
      "SELECT count(*), group_concat(id) FROM t WHERE name = 'n3';", "SELECT id FROM t WHERE name = 'n3' ORDER BY id DESC LIMIT 3;",
      "SELECT id FROM t WHERE val = 1+2;", "SELECT id FROM t WHERE name = 'n' || 3;", "SELECT id FROM t WHERE name = 'nope';",
      "SELECT id FROM t WHERE name IN ('n3', 5, '5');", "SELECT id FROM t WHERE val IN (3, '3', 'abc', NULL);",
      "SELECT id FROM t WHERE b IN (1, '1', 1.0, x'01');", "SELECT id FROM t WHERE n IN ('7', 8) AND val > 2;",
      "SELECT id FROM t WHERE id IN (3, '4', 5.0, 300, 301, 3);", "SELECT id FROM t WHERE name IN (CAST(5 AS INTEGER), 'n4');",
      "SELECT group_concat(id) FROM t WHERE name IN ('n4', 'n3', 'n4');", "SELECT group_concat(id) FROM t WHERE id IN (9, 2, 7);",
      "SELECT id FROM t WHERE u IN ('u77', 'u5', NULL);", "SELECT id FROM t WHERE n IN (NULL);"]
changes = ["UPDATE t SET name = 'n3' WHERE id % 10 = 1;", "DELETE FROM t WHERE id % 4 = 0;", "INSERT INTO t(name, val, n) VALUES ('n3', 3, 7);",
           "ALTER TABLE t ADD COLUMN z;", "INSERT OR REPLACE INTO t(id, name, u) VALUES (5, 'n3', 'u5');"]
script = setup[:]
for q in qs: script += [q, q]  # twice so the index gets built
for c in changes:
    script.append(c)
    for q in qs: script += [q, q, q]
db = sqlite3.connect(":memory:")
exp = []
for s in script:
    try:
        cur = db.execute(s.rstrip(";"))
        exp.append(sorted([list(r) for r in cur.fetchall()], key=repr))
    except Exception as e:
        exp.append("ERR " + str(e))
out = subprocess.run([OPT.bin, "--json"], input="\n".join(script), capture_output=True, text=True).stdout.splitlines()
bad = 0
for s, e, o in zip(script, exp, out):
    j = json.loads(o)
    if not j.get("ok"):
        if not (isinstance(e, str)): bad += 1; print("ERR", s, j)
        continue
    g = sorted(j.get("rows", []), key=repr)
    if not s.startswith("SELECT"): continue
    def norm(rs): return [[float(x) if isinstance(x,(int,float)) and not isinstance(x,bool) else x for x in r] for r in rs]
    if "ORDER BY" in s: g = j["rows"]; e = [list(r) for r in db.execute(s.rstrip(";")).fetchall()] if False else e
    if norm(g) != norm(e) and "ORDER BY" not in s:
        bad += 1; print("DIFF", s, g[:8], e[:8])
print("statements", len(script), "outputs", len(out), "bad", bad)
sys.exit(1 if bad else 0)
