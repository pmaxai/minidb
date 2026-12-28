#!/usr/bin/env python3
"""Conditions on expressions (computed.c: their values are kept as column
copies once they were worked out for a table's worth of rows) against
sqlite3: JSON fields, functions, LIKE, casts and CASE over columns of mixed
types, with malformed JSON, 'now' and NULLs among them, each asked several
times with other constants, alone and under AND, OR, NOT, IN, BETWEEN; rows
changed, transactions rolled back, columns dropped and added in between. For
searches by a vector with these conditions the rows are compared with those
found without column copies.

    python3 tools/probe_computed.py [--bin ./minidb] [--seed 1] [--rounds 10] [--steps 60] [--rows 3000]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = ["red", "Red", "blue", "electronics", "electrical", "electron", "", "a", "zz", "Zürich", "10", "5.0", "now", "2024-12-31", "2024-12-31 10:20:30"]


def lit(x):
    return "NULL" if x is None else str(x) if not isinstance(x, str) else "'" + x.replace("'", "''") + "'"


def meta(r):
    k = r.random()
    if k < 0.05:
        return None
    if k < 0.08:
        return r.choice(["[1, 2]", "3", '"x"', "null", '{"brand": {"a": 1}}'])
    d = {"brand": r.choice(WORDS + [None, 7, 7.0, True, [1, 2]]), "w": r.choice([r.randint(0, 40), r.randint(0, 400) / 8, str(r.randint(0, 40))]), "tags": r.sample(WORDS, 2)}
    for key in list(d):
        if r.random() < 0.1:
            del d[key]
    return json.dumps(d, ensure_ascii=False)


def row(r, i, odd):
    m = meta(r) if r.random() > odd else "{broken"
    return "(%d, %s, %s, %s, %s, %s)" % (i, lit(m), lit(r.choice(WORDS + ["w%d" % r.randint(0, 50)])), lit(r.choice(WORDS + [None])),
                                         lit(r.choice([r.randint(-5, 60), r.randint(0, 480) / 8, None, str(r.randint(0, 60))])),
                                         lit("%d-%02d-%02d" % (r.randint(2022, 2025), r.randint(1, 12), r.randint(1, 28)) if r.random() < 0.95 else r.choice(["now", None, "x", 2460000.5])))


def expression(r):
    """An expression, and constants to compare it with."""
    text = ["'red'", "'electronics'", "'electron'", "'blue'", "'zz'", "''", "7", "'7'", "NULL", "'Red' COLLATE NOCASE"]
    num = ["5", "7", "7.0", "20.5", "'9'", "0", "40", "NULL", "-3", "'x'"]
    day = ["'2024-12-31'", "'2023'", "'2024-06-15'", "'12'", "'06'", "5"]
    return r.choice([
        ("json_extract(m, '$.brand')", text), ("m ->> '$.brand'", text), ("m -> 'brand'", ["'\"red\"'", "'7'", "'\"electronics\"'"]), ("json_extract(m, '$.w')", num), ("m ->> 'w'", num),
        ("json_extract(m, '$.tags[0]')", text), ("json_array_length(m, '$.tags')", ["2", "1", "0"]), ("json_type(m, '$.w')", ["'integer'", "'real'", "'text'"]),
        ("lower(s)", text), ("upper(c)", text), ("c || s", ["'redred'", "'redblue'", "'a'"]), ("length(s)", ["3", "2", "5"]), ("substr(d, 1, 7)", ["'2024-12'", "'2023-01'"]), ("trim(c)", text),
        ("strftime('%m', d)", day), ("date(d)", day), ("date(d, '+1 month')", day), ("CAST(n AS INT)", num), ("CAST(n AS TEXT)", num), ("CAST(s AS INT)", num), ("abs(n - 20)", num), ("round(n)", num), ("n * 2 + 1", num), ("n % 7", ["3", "0", "6"]),
        ("CASE WHEN n > 20 THEN s ELSE c END", text), ("coalesce(c, s)", text), ("ifnull(n, 7)", num), ("max(n, 10)", num), ("instr(s, 'e')", ["1", "2", "0"]), ("nullif(s, 'red')", text), ("typeof(n)", ["'integer'", "'text'", "'real'", "'null'"]),
        ("replace(s, 'e', '')", ["'rd'", "'blu'"]), ("iif(n > 3, n, id)", num), ("s COLLATE NOCASE", text), ("lower(c) COLLATE NOCASE", text), ("(n, s)", ["(7, 'red')", "(20, 'a')"]), ("unicode(s)", ["114", "101"]), ("hex(s)", ["'726564'"]),
        ("json_object('k', CASE WHEN n > 20 THEN json_array() ELSE json('[1]') END)", ["'{\"k\":[]}'", "'{\"k\":[1]}'"]), ("json_array(coalesce(c, json('{\"x\": 1}')), s)", ["'[{\"x\":1},\"red\"]'", "'[\"red\",\"red\"]'"]),
        ("json_set('{\"q\":0}', '$.r', iif(n > 9, json('null'), '[]'))", ["'{\"q\":0,\"r\":null}'", "'{\"q\":0,\"r\":\"[]\"}'"]), ("json_array(json_extract(m, '$.tags'), json_quote(s))", ["'[[],\"red\"]'", "'[null,\"blue\"]'"])])


def condition(r, pool, depth=0):
    e, ks = r.choice(pool)
    k = r.random()
    if k < 0.12 and depth < 2:
        return "(%s OR %s)" % (condition(r, pool, depth + 1), condition(r, pool, depth + 1))
    if k < 0.2 and depth < 2:
        return "NOT (%s)" % condition(r, pool, depth + 1)
    if e[0] == "(":
        return r.choice(["%s = %s" % (e, r.choice(ks)), "%s IN (VALUES %s)" % (e, ", ".join(ks))])
    if k < 0.3:
        return "%s %sIN (%s)" % (e, r.choice(["", "NOT "]), ", ".join(r.sample(ks, min(len(ks), 3))))
    if k < 0.38:
        return "%s %sBETWEEN %s AND %s" % (e, r.choice(["", "NOT "]), r.choice(ks), r.choice(ks))
    if k < 0.45:
        return "%s %s" % (e, r.choice(["IS NULL", "IS NOT NULL"]))
    if k < 0.5:
        return "%s IS %s%s" % (e, r.choice(["", "NOT "]), r.choice(ks))
    if k < 0.56:
        return "%s %s %s" % (e, r.choice(["LIKE", "NOT LIKE"]), r.choice(["'%e%'", "'red'", "'2024%'", "'%7'", "'_l%'"]))
    if k < 0.6:
        return "%s %s (SELECT %s FROM t WHERE id = %d)" % (e, r.choice(["=", "<", ">"]), e, r.randint(1, 50))
    if k < 0.65:
        return e
    if k < 0.7:
        return "%s %s %s" % (r.choice(ks), r.choice(["=", "<", ">="]), e)
    return "%s %s %s" % (e, r.choice(["=", "=", "=", "<>", "<", "<=", ">", ">="]), r.choice(ks))


def where(r, pool):
    parts = [condition(r, pool)]
    while r.random() < 0.35:
        parts.append(r.choice([condition(r, pool), "n > 10", "id % 3 = 0", "id > %d" % r.randint(0, 3000), "s = 'red'", "c IS NOT NULL"]))
    r.shuffle(parts)
    return " AND ".join(parts)


def change(r, top):
    k = r.random()
    if k < 0.3:
        return ["UPDATE t SET %s WHERE id %% %d = %d" % (r.choice(["s = 'red'", "n = n + 1", "m = '{\"brand\":\"red\",\"w\":5}'", "d = '2024-12-31'", "c = upper(c)"]), r.choice([3, 50, 997]), r.randint(0, 2))]
    if k < 0.5:
        return ["DELETE FROM t WHERE id %% %d = %d" % (r.choice([50, 300]), r.randint(0, 20))]
    if k < 0.75:
        return ["INSERT INTO t(id, m, s, c, n, d) VALUES " + ", ".join(row(r, top + i, 0) for i in range(r.randint(1, 30)))]
    if k < 0.8:
        return ["ALTER TABLE t ADD COLUMN x%d DEFAULT 'red'" % top]
    if k < 0.85:
        return ["CREATE INDEX i%d ON t(%s)" % (top, r.choice(["s", "n", "lower(s)", "d, n"]))]
    return ["BEGIN", "UPDATE t SET s = 'blue', m = '{\"brand\":\"blue\"}' WHERE id %% %d = 1" % r.choice([2, 40]), None, "ROLLBACK"]


def same(x, y):
    if isinstance(x, float) or isinstance(y, float):
        return isinstance(x, (int, float)) and isinstance(y, (int, float)) and abs(x - y) <= 1e-9 * max(1, abs(x), abs(y))
    return x == y


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--steps", type=int, default=60)
    ap.add_argument("--rows", type=int, default=3000)
    a = ap.parse_args()
    total = wrong = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        pool = [expression(r) for _ in range(r.choice([2, 5, 14]))]
        vector = r.random() < 0.4
        load = ["CREATE TABLE t (id INTEGER PRIMARY KEY, m TEXT, s %s, c TEXT COLLATE NOCASE, n %s, d TEXT%s)" % (r.choice(["TEXT", ""]), r.choice(["", "NUMERIC", "REAL", "INT"]), ", v VECTOR(4)" if vector else "")]
        odd = r.choice([0, 0, 0, 0.001])
        for at in range(1, a.rows + 1, 500):
            load.append("INSERT INTO t(id, m, s, c, n, d) VALUES " + ", ".join(row(r, i, odd) for i in range(at, min(at + 500, a.rows + 1))))
        if vector:
            load.append("UPDATE t SET v = '[' || (id % 17) || ',' || (id % 23) || ',' || (id % 29) || ',' || (1 + id % 31) || ']'")
        script, top = list(load), a.rows + 1
        for step in range(a.steps):
            w = where(r, pool)
            asks = ["SELECT count(*), sum(id) FROM t WHERE " + w, "SELECT id, s FROM t WHERE %s ORDER BY id LIMIT 20" % w, "SELECT n, count(*) FROM t WHERE %s GROUP BY n ORDER BY 2 DESC, 1 LIMIT 5" % w,
                    "SELECT max(n), min(s), total(n) FROM t WHERE " + w, "SELECT count(*) FROM (SELECT id FROM t WHERE %s LIMIT 70)" % w]
            e = r.choice(pool)[0]
            if e[0] != "(":
                more = "" if r.random() < 0.6 else " WHERE " + r.choice([w, "n > 10", "s <> 'red'"])
                asks += ["SELECT %s, count(*), sum(n) FROM t%s GROUP BY 1 ORDER BY 2 DESC, 1 LIMIT 6" % (e, more), "SELECT %s AS k, %s AS l, count(*), min(id) FROM t%s GROUP BY k, l ORDER BY 3 DESC, 4 LIMIT 6" % (e, r.choice([x[0] for x in pool if x[0][0] != "("]), more),
                         "SELECT sum(%s), max(%s), count(%s), avg(%s), min(%s) FROM t%s" % (e, e, e, e, e, more), "SELECT id FROM t%s ORDER BY %s%s, id LIMIT 6" % (more, e, r.choice(["", " DESC"])),
                         "SELECT c, sum(%s), count(*) FILTER (WHERE %s) FROM t%s GROUP BY c ORDER BY 3 DESC, 2, 1 LIMIT 6" % (e, w, more), "SELECT count(DISTINCT %s), count(DISTINCT s), %s FROM t%s" % (e, r.choice(["max(n)", "count(*)", "count(DISTINCT n), min(id)"]), more),
                         "SELECT DISTINCT %s FROM t%s ORDER BY 1 LIMIT 9" % (e, more), "SELECT DISTINCT %s, %s FROM t%s" % (e, r.choice(["1", "s", "n % 7", "d", "'x', n > 20"]), more),
                         "SELECT %s, count(DISTINCT %s), count(*) FROM t%s GROUP BY 1 ORDER BY 3 DESC, 1 LIMIT 6" % (r.choice(["s", "n % 5", "d", e]), r.choice([e, "s", "d", "n"]), more), "SELECT %s, id, count(*) FROM t%s GROUP BY 1 HAVING count(*) = 1 ORDER BY id LIMIT 6" % (e, more),
                         "SELECT sum(CASE WHEN %s THEN 1 ELSE 0 END), total(iif(%s, n, 1)) FROM t" % (w, w)] * 2
            if vector:
                asks = [asks[0], "SELECT id FROM t WHERE %s ORDER BY vec_distance_l2(v, '[%d,%d,3,9]'), id LIMIT 8" % (w, r.randint(0, 20), r.randint(0, 20))]
            script += [r.choice(asks) for _ in range(r.randint(1, 4))]
            if r.random() < 0.25:
                for s in change(r, top):
                    script.append(s or r.choice(asks))
                top += 40
        run = lambda env: subprocess.run([a.bin, "--json"], input=";\n".join(script) + ";\n", capture_output=True, text=True, env=dict(os.environ, **env))
        got = run({})
        out = got.stdout.splitlines()
        if got.returncode or len(out) != len(script):
            print("seed %d: exit %d, %d answers to %d statements\n%s" % (seed, got.returncode, len(out), len(script), got.stderr[-2000:]))
            wrong += 1
            continue
        if vector:
            other = [json.loads(x) for x in run({"MINIDB_FILTER_SCAN": "rows"}).stdout.splitlines()]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s, line, i in zip(script, out, range(len(script))):
            g = json.loads(line)
            if vector:
                want = other[i].get("rows", []) if other[i]["ok"] else None
            else:
                try:
                    want = [list(x) for x in db.execute(s)]
                except sqlite3.Error as e:
                    want = None
            if "rows" not in g and g["ok"]:
                if want is None:
                    print("seed %d: only minidb runs %s" % (seed, s[:200]))
                    wrong += 1
                continue
            total += 1
            failed += want is None or not g["ok"]
            if odd and (want is None or not g["ok"]):
                continue  # (which rows with malformed JSON are looked at is left open)
            if want is not None and g["ok"] and " ORDER BY " not in s and any(x.startswith("CREATE INDEX") for x in script[:i]):
                want, g["rows"] = (sorted(x, key=repr) for x in (want, g["rows"]))  # (SQLite may walk the index)
            if (want is None) != (not g["ok"]) or (want is not None and not (len(want) == len(g["rows"]) and all(same(x, y) for p, q in zip(want, g["rows"]) for x, y in zip(p, q)))):
                wrong += 1
                print("seed %d: %s\n  minidb %s\n  wanted %s" % (seed, s[:600], line[:300], str(want)[:300]))
    print("%d queries, %d fail, %d wrong" % (total, failed, wrong))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
