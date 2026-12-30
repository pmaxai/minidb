#!/usr/bin/env python3
"""Aggregate FILTER (WHERE …) clauses against sqlite3: count(*), count(x),
sum, total, avg, min, max (with bare columns, of whole tables and groups, with
and without indexes), group_concat (also with
DISTINCT and ORDER BY) filtered by random conditions, over whole tables,
GROUP BY groups (also in HAVING) and windows; outputs in order.

  tools/probe_filter.py [--bin B] [--seed S] [--rounds N]
"""
import json, random, re, sqlite3, subprocess, sys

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
        if k < 0.3: return f"'{r.choice(['a', 'b', 'B', '1', 'x'])}'"
        if k < 0.4: return f"{r.randint(0, 5)}.5"
        return str(r.randint(0, 6))

    plain = r.random() < 0.3 # (a rowid without a name of its own)
    setup = [f"CREATE TABLE t ({'' if plain else 'id INTEGER PRIMARY KEY, '}g, a, b INTEGER, c TEXT)",
             "INSERT INTO t (g, a, b, c) VALUES " + ", ".join(
                 f"({r.randint(0, 3)}, {val()}, {val()}, {val()})" for _ in range(30))]
    setup += [f"CREATE INDEX i{k} ON t ({x})" for k, x in enumerate(r.sample(["a", "g", "g, a", "b", "c DESC"], r.choice([0, 0, 1, 2])))]
    conds = ["a > 2", "b IS NULL", "c = 'a'", "a < b", "g = 1", "0", "1", "b BETWEEN 1 AND 4", "c IS NOT NULL",
             "id % 2 = 0"]
    aggs = ["count(*)", "count()", "count(a)", "count(DISTINCT b)", "sum(a)", "total(b)", "avg(a)", "min(c)",
            "max(b)", "group_concat(c)", "group_concat(a, '|')", "group_concat(DISTINCT c)",
            "group_concat(c ORDER BY id DESC)", "string_agg(c, ',')", "json_group_array(a)",
            "json_group_array(DISTINCT c)", "json_group_array(b ORDER BY id DESC)", "json_group_object(c, a)"]

    def agg():
        return f"{r.choice(aggs)} FILTER (WHERE {r.choice(conds)})"

    qs = []
    for _ in range(40):
        k = r.random()
        if k < 0.3:
            qs.append(f"SELECT {agg()}, {agg()} FROM t")
        elif k < 0.6:
            qs.append(f"SELECT g, {agg()}, {agg()} FROM t GROUP BY g ORDER BY g")
        elif k < 0.7:
            qs.append(f"SELECT g, {agg()} FROM t GROUP BY g HAVING {agg()} > 1 ORDER BY g")
        elif k < 0.8:
            where = r.choice(["", "", " WHERE b > 2", " WHERE g = 1", " WHERE a > 100"])
            by = r.choice(["", "", " GROUP BY g ORDER BY g"])
            qs.append(f"SELECT {r.choice(['min', 'max'])}({r.choice('abc')}) FILTER (WHERE {r.choice(conds)}), c, id{r.choice(['', ', count(*)', ', sum(a) FILTER (WHERE b > 3)'])} FROM t{where}{by}")
        else:
            frame = r.choice(["", " ROWS BETWEEN 1 PRECEDING AND CURRENT ROW", " ROWS UNBOUNDED PRECEDING"])
            part = r.choice(["", "PARTITION BY g "])
            fn = r.choice(["count(*)", "sum(a)", "total(b)", "avg(b)", "min(a)", "max(c)", "group_concat(c)"])
            qs.append(f"SELECT id, {fn} FILTER (WHERE {r.choice(conds)}) OVER ({part}ORDER BY id{frame}) FROM t ORDER BY id")
    if plain:
        qs = [re.sub(r"\bid\b", "rowid", q) for q in qs]
    out = subprocess.run([binp, '--json'], input=";\n".join(setup + qs) + ";\n", capture_output=True,
                         text=True).stdout.strip().split("\n")
    db = sqlite3.connect(':memory:', isolation_level=None)
    for s in setup: db.execute(s)
    for q, o in zip(qs, out[len(setup):]):
        total += 1
        try: ref = ('ok', [list(x) for x in db.execute(q).fetchall()])
        except Exception as e: ref = ('err', str(e))
        d = json.loads(o)
        got = ('ok', d.get('rows', [])) if d['ok'] else ('err', d['error']['message'])
        if got != ref:
            bad += 1
            if bad <= 5: print('BAD', seed, q, '\n   minidb', str(got)[:200], '\n   sqlite', str(ref)[:200])
print(total, 'queries', bad, 'differ')
sys.exit(1 if bad else 0)
