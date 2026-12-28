#!/usr/bin/env python3
"""UPDATE … FROM against sqlite3: a target table updated from another
table, a FROM subquery with GROUP BY, a self-join and two FROM tables,
with WHERE terms on both sides, OR IGNORE / OR REPLACE against a UNIQUE
column, RETURNING, and an index on the join column in odd seeds; the
table and changes() compared after every statement. The FROM side has
one matching row per target row (which of several SQLite takes depends
on its join order).

  tools/probe_update_from.py [--bin B] [--seed S] [--rounds N]
"""
import json, random, sqlite3, subprocess, sys

from probe_options import options

OPT = options(20)

binp = OPT.bin
rounds = OPT.rounds
bad = total = 0
for seed in range(OPT.seed, OPT.seed + rounds):
    r = random.Random(seed)

    def val():
        k = r.random()
        if k < 0.12: return 'NULL'
        if k < 0.3: return f"'{r.choice(['a', 'b', '1', 'x'])}'"
        return str(r.randint(0, 9))

    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, k INTEGER, a, b UNIQUE)",
             "CREATE TABLE s (k INTEGER PRIMARY KEY, x, y)",
             "INSERT INTO t (k, a, b) VALUES " + ", ".join(f"({r.randint(0, 12)}, {val()}, {i})" for i in range(25)),
             "INSERT INTO s (k, x, y) VALUES " + ", ".join(f"({k}, {val()}, {val()})" for k in r.sample(range(15), 10))]
    if seed % 2:
        setup.append("CREATE INDEX t_k ON t (k)")
    qs = []
    for _ in range(25):
        k = r.random()
        oc = r.choice(['', '', 'OR IGNORE ', 'OR REPLACE '])
        w = r.choice(['', ' AND t.a IS NOT NULL', ' AND s.x > 3', ' AND t.id % 2 = 0'])
        if k < 0.35:
            qs.append(f"UPDATE {oc}t SET a = s.x FROM s WHERE s.k = t.k{w}")
        elif k < 0.5:
            qs.append(f"UPDATE {oc}t SET b = s.y, a = t.a || '+' FROM s WHERE t.k = s.k{w}")
        elif k < 0.65:
            qs.append(f"UPDATE t SET a = q.n FROM (SELECT k % 3 AS m, count(*) AS n FROM t GROUP BY k % 3) AS q "
                      f"WHERE q.m = t.k % 3")
        elif k < 0.75:
            qs.append(f"UPDATE t SET a = s.x FROM s JOIN s AS s2 ON s2.k = s.k WHERE s.k = t.k AND s2.y IS NOT NULL")
        elif k < 0.85:
            qs.append(f"UPDATE t SET a = s.x FROM s WHERE s.k = t.k{w} RETURNING id, a")
        else:
            qs.append(f"INSERT INTO s (k, x, y) VALUES ({r.randint(15, 30)}, {val()}, {val()})")
        qs.append("SELECT changes()")
        qs.append("SELECT * FROM t ORDER BY id")
    out = subprocess.run([binp, '--json'], input=";\n".join(setup + qs) + ";\n", capture_output=True,
                         text=True).stdout.strip().split("\n")
    db = sqlite3.connect(':memory:', isolation_level=None)
    for s in setup: db.execute(s)
    for q, o in zip(qs, out[len(setup):]):
        total += 1
        try: ref = ('ok', sorted([list(x) for x in db.execute(q).fetchall()], key=str) if 'RETURNING' in q
                    else [list(x) for x in db.execute(q).fetchall()])
        except Exception as e: ref = ('err', str(e))
        d = json.loads(o)
        rows = d.get('rows', [])
        if 'RETURNING' in q: rows = sorted(rows, key=str)
        got = ('ok', rows) if d['ok'] else ('err', d['error']['message'])
        if got != ref:
            bad += 1
            if bad <= 5: print('BAD', seed, q, '\n   minidb', str(got)[:200], '\n   sqlite', str(ref)[:200])
print(total, 'statements', bad, 'differ')
sys.exit(1 if bad else 0)
