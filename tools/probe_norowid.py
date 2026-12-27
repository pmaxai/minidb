#!/usr/bin/env python3
"""WITHOUT ROWID tables (labels.c) against sqlite3: random PRIMARY KEYs (one or
two columns, NOCASE, DESC), other indexes and UNIQUE keys; INSERT (OR REPLACE,
IGNORE), upserts, UPDATEs also of the key, DELETE, transactions, triggers;
queries without ORDER BY too, whose rows come in key order (or the index's
SQLite reads). After the changes: all rows as they come, integrity_check.

usage: tools/probe_norowid.py [--bin B] [--seed S] [--rounds N] [--steps N] [--file] [--rows N] [--plain]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def value(r):
    return r.choice([str(r.randint(-3, 30)), str(r.randint(-3, 30)), "'%s'" % r.choice(["a", "B", "b", "A", "xy", "Xy", "5", "", "m", "zz"]), "%d.5" % r.randint(0, 9), "NULL"])


def key(r):
    return r.choice([str(r.randint(0, 40)), str(r.randint(0, 40)), str(r.randint(0, 40)), "'%s%d'" % (r.choice("abAB"), r.randint(0, 9)), "'%s'" % r.choice("abcABC"), "NULL" if r.random() < 0.1 else "7"])


def table(r):
    kt = lambda: r.choice(["INTEGER", "INT", "TEXT", "", "TEXT COLLATE NOCASE", "REAL"])
    if r.random() < 0.5:
        s = "CREATE TABLE t(a %s PRIMARY KEY%s, b %s, c, d DEFAULT 'dd'" % (kt(), r.choice(["", "", " DESC"]), kt())
    else:
        s = "CREATE TABLE t(a %s, b %s, c, d DEFAULT 'dd', PRIMARY KEY(%s)" % (kt(), kt(), r.choice(["a, b", "b, a", "b", "a DESC, b", "a, b DESC", "a COLLATE NOCASE, b"]))
    if r.random() < 0.3:
        s += ", UNIQUE(%s)" % r.choice(["c", "c, a", "a, c"])
    out = [s + ") WITHOUT ROWID;"]
    for i in range(r.choice([0, 0, 1, 2])):
        out.append("CREATE %sINDEX i%d ON t(%s);" % ("UNIQUE " if r.random() < 0.15 else "", i, r.choice(["c", "b", "d", "c, b", "c, d", "b, c", "d, c"])))
    return out


def cond(r):
    c = r.choice("abcd")
    return r.choice(["a = %s" % key(r), "b = %s" % key(r), "%s = %s" % (c, value(r)), "%s > %s" % (c, value(r)), "%s <= %s" % (c, value(r)), "a BETWEEN %d AND %d" % (r.randint(0, 20), r.randint(10, 40)),
                     "%s IN (%s, %s, %s)" % (c, value(r), key(r), key(r)), "%s IS NOT NULL" % c, "a = %s AND b = %s" % (key(r), key(r)), "a > 5 AND c < 20"])


def query(r):
    cols = r.choice(["*", "*", "a", "a, b", "c", "b, c", "c, a, d", "count(*), min(a), max(c)", "d, a", "a || ':' || c"])
    s = "SELECT %s FROM t" % cols
    if r.random() < 0.6:
        s += " WHERE " + cond(r)
    if r.random() < 0.3 and "count" not in cols:
        s += " ORDER BY " + r.choice(["a", "b", "c", "a DESC", "c, a", "b, a DESC", "d DESC"])
    if r.random() < 0.2 and "count" not in cols:
        s += " LIMIT %d" % r.randint(1, 5)
    if r.random() < 0.08:
        s = "SELECT c, count(*), group_concat(a) FROM t GROUP BY c;"
    if r.random() < 0.08:
        s = "SELECT x.a, y.b FROM t x JOIN t y ON y.a = x.c;"
    if r.random() < 0.02:
        s = r.choice(["SELECT rowid FROM t;", "SELECT t.oid FROM t;", "UPDATE t SET rowid = 1;"])
    return s.rstrip(";") + ";"


def change(r):
    rows = lambda n: ", ".join("(%s, %s, %s, %s)" % (key(r), key(r), value(r), value(r)) for _ in range(n))
    k = r.random()
    if k < 0.5:
        return "INSERT %sINTO t VALUES %s;" % (r.choice(["", "", "OR REPLACE ", "OR IGNORE ", "OR FAIL "]), rows(r.choice([1, 1, 2, 6, 40])))
    if k < 0.55:
        if r.random() < 0.5:  # (many rows, by the key or not, some with the same one)
            return "INSERT %sINTO t SELECT %s, %s, c, d FROM t WHERE %s ORDER BY %s LIMIT %d;" % (
                r.choice(["", "OR REPLACE ", "OR IGNORE ", "OR IGNORE ", "OR FAIL ", "OR ABORT "]), r.choice(["a + 1000", "a || 'n'", "a", "abs(a) % 40", "c"]), r.choice(["b", "b || 'm'", "a", "c", "'x'"]),
                cond(r), r.choice(["a, b", "a, b", "a DESC, b", "c, a, b", "d, b, a"]), r.choice([20, 60, 60]))
        return "INSERT OR IGNORE INTO t(a, b, c) SELECT %s, %s, d FROM t LIMIT 5;" % (r.choice(["a + 1", "b", "c"]), r.choice(["b", "a", "7"]))
    if k < 0.62:
        if r.random() < 0.3:
            return "INSERT INTO t AS q VALUES %s ON CONFLICT DO UPDATE SET c = excluded.c, d = q.a || 'q' WHERE q.b IS NOT excluded.d;" % rows(r.choice([1, 3]))
        if r.random() < 0.5:  # (the key changes, too: later rows meet the changed ones)
            sets = r.sample(["a = excluded.c", "a = excluded.b", "b = excluded.a", "a = t.a || 'k'", "b = t.b + 1", "a = %s" % key(r), "c = excluded.d", "d = t.c"], r.choice([1, 2]))
            sets = [x for i, x in enumerate(sets) if x.split()[0] not in [y.split()[0] for y in sets[:i]]]
            return "INSERT INTO t %s ON CONFLICT DO UPDATE SET %s%s;" % (r.choice(["VALUES " + rows(r.choice([2, 4, 7])), "SELECT a, b, c, d FROM t WHERE true LIMIT 6", "SELECT a, b, d, c FROM t WHERE %s" % cond(r)]), ", ".join(sets), r.choice(["", "", " RETURNING a, b, c"]))
        return "INSERT INTO t VALUES %s ON CONFLICT DO UPDATE SET c = excluded.c, d = 'up';" % rows(r.choice([1, 3]))
    if k < 0.85:
        s = r.sample(["a = %s" % key(r), "b = %s" % key(r), "c = %s" % value(r), "d = %s" % value(r), "a = a + 1", "a = a || 'z'", "b = c", "c = a"], r.choice([1, 1, 2]))
        return "UPDATE %st%s SET %s WHERE %s;" % (r.choice(["", "", "OR IGNORE ", "OR REPLACE ", "OR FAIL "]), r.choice(["", "", " AS q", " NOT INDEXED"]), ", ".join(s), cond(r))
    if r.random() < 0.2:
        return "DELETE FROM t AS q WHERE q.%s;" % cond(r)
    return "DELETE FROM t WHERE %s;" % cond(r)


def script(r, steps, rows):
    s = table(r) + ["CREATE TABLE log(m);"]
    if rows:
        s.append("WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < %d) INSERT OR IGNORE INTO t SELECT (v * 7919) %% %d, v %% 50, v %% 13, v FROM n;" % (rows, rows * 2))
    if r.random() < 0.2:
        s.append("CREATE TRIGGER tr AFTER %s ON t BEGIN INSERT INTO log VALUES (%s); END;" % r.choice([("INSERT", "new.a || ' ' || new.c"), ("UPDATE", "old.a || '>' || new.a"), ("DELETE", "old.a || old.b")]))
    for _ in range(steps):
        k = r.random()
        if k < 0.06:
            s.append(r.choice(["BEGIN;", "COMMIT;", "ROLLBACK;", "SAVEPOINT x;", "ROLLBACK TO x;", "RELEASE x;"]))
        elif k < 0.6:
            s.append(change(r))
            s += ["SELECT changes(), last_insert_rowid();", "SELECT * FROM t;"]
        else:
            s.append(query(r))
    return s + ["SELECT * FROM t;", "SELECT * FROM t ORDER BY a, b;", "SELECT * FROM log;", "PRAGMA index_list(t);", "PRAGMA table_info(t);", "PRAGMA integrity_check;"]


def loose(rows):
    return sorted(repr([sorted(x.split(",")) if isinstance(x, str) else x for x in r]) for r in rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=200)
    ap.add_argument("--steps", type=int, default=40)
    ap.add_argument("--rows", type=int, default=0, help="so many rows at the start")
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--schema", action="store_true", help="print the table of a difference too")
    ap.add_argument("--plain", action="store_true", help="for tools/procs_shell.py: without changes(), rows compared without their order (integrity_check looks at it after each change)")
    a = ap.parse_args()
    asked = failed = differ = order = left = 0
    for seed in range(a.seed, a.seed + a.rounds):
        s = script(random.Random(seed), a.steps, a.rows)
        if a.plain: # (which rows a LIMIT without ORDER BY takes depends on the way they are read)
            s = [x for q in s if not q.startswith("SELECT changes()") and "LIMIT" not in q for x in ([q] if q.startswith("SELECT") else [q, "PRAGMA integrity_check;"])]
        db = sqlite3.connect(":memory:", isolation_level=None)
        with tempfile.TemporaryDirectory() as d:
            run = subprocess.run([a.bin, "--json"] + ([os.path.join(d, "t.db")] if a.file else []), input="\n".join(s) + "\n", capture_output=True, text=True)
        out = run.stdout.splitlines()
        if len(out) != len(s):
            print("seed %d: %d answers for %d statements\n%s" % (seed, len(out), len(s), run.stderr[:1500]))
            differ += 1
        half = 0  # behind an OR FAIL that failed: which rows were changed before is a matter of the way they are read
        for q, line in zip(s, out):
            asked += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q).fetchall()]
            except sqlite3.Error as e:
                want = str(e)
            if isinstance(want, str) and not got["ok"]:
                failed += 1
                same = got["error"]["message"] == want or "constraint failed" in want
            else:
                same = got["ok"] and (got.get("rows", []) == want or (a.plain and loose(got.get("rows", [])) == loose(want)))
            half = 3 if "OR FAIL" in q and isinstance(want, str) else half - 1
            if not same and half > 0:
                left += 1
                break
            if not same:
                differ += 1
                order += got["ok"] and not isinstance(want, str) and sorted(map(repr, got.get("rows", []))) == sorted(map(repr, want))
                if differ <= 8:
                    print("seed %d: %s\n  minidb %s\n  sqlite %s" % (seed, q, line[:500], str(want)[:500]))
                if a.schema:
                    print("seed %d: %s | %s" % (seed, q, " ".join(x for x in s if x.startswith("CREATE"))))
                break
    print("%d statements, %d fail, %d differ (%d only in the order of the rows), %d OR FAIL changed other rows" % (asked, failed, differ, order, left))
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
