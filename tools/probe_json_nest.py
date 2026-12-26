#!/usr/bin/env python3
"""JSON functions inside JSON functions, against both versions of sqlite3
where they agree (tools/two_sqlites.py): which texts count
as JSON (the subtype marks, Expr.json_own): as direct arguments, through
CASE, coalesce(), subqueries, WITH tables, views, groups and windows; and
the text of numbers, strings with escapes and long values.

  tools/probe_json_nest.py [--bin ./minidb] [--rounds N] [--seed N]"""
import argparse
import json
import random
import subprocess
import sys

import two_sqlites


def leaf(r):
    return r.choice(["a", "b", "c", "d", "NULL", "1", "-7", "2.5", "1e300", "0.1", "1.0 / 3", "a * 0.37", "'x'", "'it''s \"q\" \\ /'", "char(9, 10, 1) || c", "'é€'", "'[1,2]'", "'{\"k\": 1}'", "9223372036854775807", "c || c", "''"])


def expr(r, d=0):
    if d > 3 or r.random() < 0.25:
        return leaf(r)
    e = lambda: expr(r, d + 1)
    k = r.randrange(17)
    if k < 3:
        return "json_array(%s)" % ", ".join(e() for _ in range(r.randint(0, 3)))
    if k < 6:
        return "json_object(%s)" % ", ".join("%s, %s" % (r.choice(["'k%d'" % i, "c", "'é\"'"]), e()) for i in range(r.randint(0, 3)))
    return [lambda: "json('[1, {\"a\": 2.50}, \"x\"]')", lambda: "json_quote(%s)" % e(), lambda: "json_set('{\"a\":1}', '$.%s', %s)" % (r.choice("ab"), e()), lambda: "json_insert('[1]', '$[#]', %s)" % e(),
            lambda: "CASE WHEN a > 3 THEN %s ELSE %s END" % (e(), e()), lambda: "coalesce(%s, %s)" % (e(), e()), lambda: "(SELECT %s)" % e(), lambda: "json_object('k', %s) -> '$.k'" % e(),
            lambda: "json_pretty(json_array(%s))" % e(), lambda: "json_remove(json_array(%s, 2), '$[1]')" % e(), lambda: "upper(%s)" % e()][k - 6]()


def query(r):
    k = r.random()
    if k < 0.5:
        return "SELECT %s FROM t ORDER BY id" % ", ".join(expr(r) for _ in range(r.randint(1, 2)))
    if k < 0.6:
        return "SELECT json_group_array(%s) FROM (SELECT * FROM t ORDER BY id)" % expr(r)
    if k < 0.66:
        return "SELECT json_group_object(%s, %s) FROM (SELECT * FROM t ORDER BY id)" % (r.choice(["c", "'k' || a"]), expr(r))
    if k < 0.74:
        return "SELECT b, json_object('g', json_group_array(%s), 'n', count(*)) FROM (SELECT * FROM t ORDER BY id) GROUP BY b" % expr(r)
    if k < 0.84:
        return "SELECT %s FROM (SELECT id, %s AS a, b, c, d FROM t) ORDER BY id" % (r.choice(["json_array(a)", "json_object('x', a, 'y', json_array(a, b))", "json_quote(a)", "a"]), expr(r, 1))
    if k < 0.92:
        return "WITH w AS (SELECT id, %s AS x FROM t) SELECT %s FROM w ORDER BY id" % (expr(r, 1), r.choice(["json_array(x)", "json_object('x', x)", "json_group_array(x)", "x"]))
    return "SELECT %s FROM v ORDER BY id" % r.choice(["json_array(j)", "json_object('j', j, 'k', json_array(1))", "j", "json_group_array(j)", "json_array(j, %s)" % expr(r, 1)])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b INT, c TEXT, d REAL)",
                "INSERT INTO t VALUES " + ", ".join("(%d, %s, %d, %s, %s)" % (i, r.choice(["NULL", str(r.randint(0, 9))]), r.randint(0, 2), r.choice(["'t%d'" % i, "'a\"b'", "'long text that goes on " + "z" * r.randint(0, 90) + "'"]), r.choice(["NULL", repr(r.random()), repr(r.randint(0, 99) / 4)])) for i in range(1, 9)),
                "CREATE VIEW v AS SELECT id, %s AS j FROM t" % expr(r)]
        qs = [query(r) for _ in range(200)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + qs) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(load):]
        if len(out) != len(qs):
            print(f"seed {seed}: {len(out)} answers to {len(qs)}")
            sys.exit(1)
        for q, line, (w, old) in zip(qs, out, two_sqlites.both(load + qs)[len(load):]):
            g = json.loads(line)
            if isinstance(w, str) != isinstance(old, str) or (not isinstance(w, str) and w != old):
                continue
            total += 1
            if (isinstance(w, str) and g["ok"]) or (not isinstance(w, str) and json.dumps(g.get("rows")) != json.dumps(w)):
                bad += 1
                if bad <= 5:
                    i = next((i for i, (x, y) in enumerate(zip(g.get("rows", []), w)) if x != y), 0)
                    print(f"seed {seed}: {q}\n  {load[2]}\n  minidb {str(g.get('rows', [g.get('error')])[i:i + 1])[:500]}\n  sqlite {str(w[i:i + 1] if not isinstance(w, str) else w)[:500]}")
    print(f"{total} queries, {bad} differ")
    sys.exit(bad > 0)


main()
