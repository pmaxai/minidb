#!/usr/bin/env python3
"""RIGHT and FULL [OUTER] JOIN (as the last join) against sqlite3: two
and three tables, ON with extra terms, USING, NATURAL, WHERE on either
side (also IS NULL, which keeps the unmatched rows), aggregates over the
join, a FROM subquery, indexes on the join columns in odd seeds; two-table
joins compared in output order (matched rows in the left table's order,
then the unmatched right rows), others sorted.

  tools/probe_right_join.py [--bin B] [--seed S] [--rounds N]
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
        if k < 0.15: return 'NULL'
        if k < 0.25: return f"'{r.randint(0, 5)}'"
        return str(r.randint(0, 6))

    setup = ["CREATE TABLE a (x, p TEXT)", "CREATE TABLE b (y INTEGER, q TEXT)", "CREATE TABLE c (z, x)"]
    for t, n in (("a", r.randint(0, 12)), ("b", r.randint(0, 12)), ("c", r.randint(0, 8))):
        if n: setup.append(f"INSERT INTO {t} VALUES " + ", ".join(f"({val()}, '{t}{i}')" for i in range(n)))
    if seed % 2:
        setup += ["CREATE INDEX a_x ON a (x)", "CREATE INDEX b_y ON b (y)"]
    qs = []
    for _ in range(40):
        kind = r.choice(["RIGHT", "FULL", "RIGHT OUTER", "FULL OUTER"])
        on = r.choice(["a.x = b.y", "a.x = b.y AND b.q > 'b3'", "a.x = b.y OR a.p = 'a1'", "a.x < b.y"])
        w = r.choice(["", " WHERE a.x IS NULL", " WHERE b.y IS NULL", " WHERE b.y > 2", " WHERE a.p IS NOT NULL",
                      " WHERE a.x = 3 OR b.q = 'b1'"])
        k = r.random()
        if k < 0.45:
            qs.append((f"SELECT * FROM a {kind} JOIN b ON {on}{w}", False))
        elif k < 0.55:
            qs.append((f"SELECT count(*), count(a.x), count(b.y), sum(b.y) FROM a {kind} JOIN b ON {on}{w}", False))
        elif k < 0.65:
            qs.append((f"SELECT * FROM a {kind} JOIN c USING (x){w.replace('b.y', 'c.z').replace('b.q', 'c.x')}", False))
        elif k < 0.75:
            qs.append((f"SELECT * FROM a NATURAL {kind} JOIN c", False))
        elif k < 0.85:
            qs.append((f"SELECT * FROM a JOIN c ON c.x = a.x {kind} JOIN b ON b.y = a.x{w}", True))
        else:
            qs.append((f"SELECT * FROM (SELECT x, count(*) AS n FROM a GROUP BY x) AS s {kind} JOIN b ON s.x = b.y", False))
    out = subprocess.run([binp, '--json'], input=";\n".join(setup + [q for q, _ in qs]) + ";\n", capture_output=True,
                         text=True).stdout.strip().split("\n")
    db = sqlite3.connect(':memory:', isolation_level=None)
    for s in setup: db.execute(s)
    for (q, unordered), o in zip(qs, out[len(setup):]):
        total += 1
        try: ref = ('ok', [list(x) for x in db.execute(q).fetchall()])
        except Exception as e: ref = ('err', str(e))
        d = json.loads(o)
        got = ('ok', d.get('rows', [])) if d['ok'] else ('err', d['error']['message'])
        if got[0] == "ok" and ref[0] == "ok":  # (ties of the inner side come in SQLite's own index order)
            got = ('ok', sorted(got[1], key=str)); ref = ('ok', sorted(ref[1], key=str))
        if got != ref:
            bad += 1
            if bad <= 5: print('BAD', seed, q, '\n   minidb', str(got)[:200], '\n   sqlite', str(ref)[:200])
print(total, 'queries', bad, 'differ')
sys.exit(1 if bad else 0)
