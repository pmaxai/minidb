#!/usr/bin/env python3
"""Triggers (trigger.c) against sqlite3: random ones (BEFORE, AFTER, UPDATE
OF, WHEN, RAISE, INSTEAD OF on a view; bodies that insert, update, delete
and select, also from the table itself) and random changes (rows of VALUES
and SELECTs, OR IGNORE / REPLACE / FAIL, upserts, UPDATE … FROM, RETURNING,
transactions and savepoints). After every statement: its answer, changes(),
total_changes(), last_insert_rowid(), and what is in all tables.
Every fourth round: a keyword table with external content (fts5(…, content =
'docs')) that triggers keep in step with its table, and MATCH queries.

--temp: some of the tables, the view and some of the triggers are TEMP.

usage: tools/probe_triggers.py [--bin B] [--seed S] [--rounds N] [--steps N] [--file] [--temp]"""
import argparse
import json
import os
import random
import re
import sqlite3
import subprocess
import sys
import tempfile

ROW = {"INSERT": ["new"], "DELETE": ["old"], "UPDATE": ["new", "old"]}


def value(r, rows=()):
    c = [str(r.randint(-3, 30)), "'%s'" % r.choice(["a", "b", "xy", "5", "", "A", "XY", "b "]), "NULL", "%d.5" % r.randint(0, 9)]
    c += ["%s.%s" % (n, f) for n in rows for f in ("id", "a", "b", "c")] * 2
    c += ["%s.a + 1" % n for n in rows] + ["%s.b || 'z'" % n for n in rows] + ["coalesce(%s.a, 0) * 2" % n for n in rows]
    return r.choice(c)


def cond(r, rows=(), table="t"):
    n = r.choice(rows) if rows else None
    c = ["%s.a > %d" % (table, r.randint(0, 20)), "%s.id = %d" % (table, r.randint(1, 12)), "%s.b IS NOT NULL" % table, "%s.id %% 3 = %d" % (table, r.randint(0, 2)),
         "%s.id IN (SELECT id FROM u WHERE a > 5)" % table]
    if n:
        c += ["%s.id = %s.id" % (table, n)] * 4 + ["%s.a = %s.a" % (table, n), "%s.id = %s.id + 1" % (table, n), "%s.b = %s.b" % (n, table), "%s.b = %s.b" % (table, n), "%s.b IN ('A', 'xy', 'B ')" % n,
              "CASE %s.b WHEN %s.b THEN 1 WHEN 'a' THEN %s.a ELSE 0 END" % (n, table, table), "%s.b BETWEEN 'A' AND %s.b" % (n, table)]
    return r.choice(c)


def body(r, rows):
    out = []
    for _ in range(r.choice([1, 1, 1, 2, 3])):
        n = r.choice(rows)
        t = r.choice(["log", "log", "u", "t"])
        out.append(r.choice([
            "INSERT INTO log(m) VALUES ('%d ' || quote(%s) || ' ' || quote(%s))" % (r.randint(1, 99), value(r, rows), value(r, rows)),
            "INSERT INTO log(m) SELECT 'n ' || count(*) || ' ' || quote(max(a)) || ' ' || quote(%s) FROM %s" % (value(r, rows), r.choice(["t", "u"])),
            "INSERT INTO log(m) VALUES (changes() || '/' || total_changes() || '/' || last_insert_rowid())",
            "INSERT %sINTO u(id, a, b) VALUES (%s, %s, %s)" % (r.choice(["", "OR IGNORE ", "OR REPLACE "]), r.choice(["%s.id" % n, "NULL", "%s.id + 100" % n]), value(r, rows), value(r, rows)),
            "INSERT INTO u(id, a) VALUES (%s.id, 1) ON CONFLICT(id) DO UPDATE SET a = coalesce(a, 0) + excluded.a, b = %s" % (n, value(r, rows)),
            "UPDATE %s SET a = %s WHERE %s" % (t if t != "log" else "u", value(r, rows), cond(r, rows, t if t != "log" else "u")),
            "UPDATE t SET c = coalesce(c, 0) + 1 WHERE id = %s.id" % n,
            "UPDATE u SET a = a + 1, b = (SELECT b FROM t WHERE t.id = %s.id) WHERE %s" % (n, cond(r, rows, "u")),
            "DELETE FROM u WHERE %s" % cond(r, rows, "u"),
            "DELETE FROM t WHERE id = %s.id + %d" % (n, r.randint(2, 5)),
            "SELECT RAISE(%s) WHERE %s.a = %d" % (r.choice(["IGNORE", "ABORT, 'no ' || %s.a" % n, "FAIL, 'stop'", "ABORT, 'x'", "IGNORE"]), n, r.randint(0, 25)),
            "SELECT CASE WHEN %s.a > 28 THEN RAISE(ABORT, 'large') END" % n,
        ]))
    return out


def trigger(r, i):
    ev = r.choice(["INSERT", "UPDATE", "DELETE", "INSERT", "UPDATE"])
    on = r.choice(["t", "t", "t", "u", "v"])
    time = "INSTEAD OF" if on == "v" else r.choice(["BEFORE", "AFTER", "AFTER", ""])
    rows = ROW[ev]
    of = " OF " + r.choice(["a", "b", "a, c", "id"]) if ev == "UPDATE" and on != "v" and r.random() < 0.4 else ""
    when = " WHEN " + r.choice(["%s.a > %d" % (r.choice(rows), r.randint(0, 20)), "%s.b IS NOT NULL" % r.choice(rows), "(SELECT count(*) FROM log) < 40",
                                "%s.a IS NOT %s.a" % (rows[0], rows[-1]), "%s.b = 'A'" % rows[0], "%s.b < 'B'" % rows[0]]) if r.random() < 0.3 else ""
    return "CREATE TRIGGER tr%d %s %s%s ON %s%s%s BEGIN %s; END;" % (i, time, ev, of, on, r.choice(["", " FOR EACH ROW"]), when, "; ".join(body(r, rows)))


def change(r):
    t = r.choice(["t", "t", "t", "u", "v"])
    rows = lambda k: ", ".join("(%s, %s, %s)" % (r.choice([str(r.randint(1, 20)), "NULL", "NULL"]), value(r), value(r)) for _ in range(k))
    k = r.random()
    if k < 0.25:
        return "INSERT INTO %s(id, a, b) VALUES %s;" % (t, rows(r.choice([1, 1, 3])))
    if k < 0.33:
        return "INSERT OR %s INTO %s(id, a, b) VALUES %s;" % (r.choice(["IGNORE", "REPLACE", "FAIL", "ABORT"]), r.choice(["t", "u"]), rows(3))
    if k < 0.4:
        return "INSERT INTO %s(a, b) SELECT a + 1, b FROM %s ORDER BY id LIMIT 3;" % (t, r.choice(["t", "u"]))
    if k < 0.48:
        return "INSERT INTO t(id, a, b) VALUES %s ON CONFLICT(id) DO %s;" % (rows(2), r.choice(["NOTHING", "UPDATE SET a = excluded.a + 1, c = 7", "UPDATE SET b = excluded.b WHERE t.a > 5"]))
    if k < 0.72:
        s = ", ".join("%s = %s" % (c, r.choice([value(r), "a + 1", "coalesce(b, 'n') || 'q'", "id * 2"])) for c in r.sample(["a", "b"] + (["c"] if t != "v" else []), r.choice([1, 1, 2])))
        return "UPDATE %s%s SET %s WHERE %s;" % (r.choice(["", "", "OR IGNORE ", "OR REPLACE "]) if t != "v" else "", t, s, cond(r, (), t))
    if k < 0.76:
        return "UPDATE t SET a = u.a, c = u.id FROM u WHERE u.id = t.id;"
    if k < 0.8:
        return "UPDATE t SET id = id + 20 WHERE id = %d;" % r.randint(1, 9)
    if k < 0.95:
        return "DELETE FROM %s WHERE %s;" % (t, cond(r, (), t))
    return "UPDATE t SET a = coalesce(a, 0) + 1 WHERE %s RETURNING id, a, c;" % cond(r)


def aliased(r, q):
    """UPDATE t SET … as UPDATE t AS k SET … now and then (no name says t. in it)."""
    if r.random() < 0.8 or " t." in q or "(t." in q or "RETURNING" in q or " FROM u" in q:
        return q
    return q.replace("UPDATE t SET", "UPDATE t AS k SET").replace("DELETE FROM t WHERE", "DELETE FROM t AS k WHERE k.id > 0 AND").replace("INSERT INTO t(", "INSERT INTO t AS k(")


def tempered(r, s):
    """Some of the CREATE statements of s with TEMP (with at most
    three triggers in the TEMP schema: from the fifth on, and RETURNING makes
    one, SQLite's order of them is a hash table's)."""
    share = r.choice([0.3, 0.5, 0.8])
    left = [3]
    names = set()

    def some(q):
        if not q.startswith(("CREATE TABLE", "CREATE VIEW", "CREATE TRIGGER")):
            return q
        temp = r.random() < share
        if q.startswith("CREATE TRIGGER"):
            temp = temp or q.split(" ON ")[1].split()[0] in names
            left[0] -= temp
            if left[0] < 0:
                return "SELECT 1;"
        elif temp:
            names.add(re.split("[ (]", q)[2])
        return q.replace("CREATE ", "CREATE TEMP ", 1) if temp else q

    return [some(q) for q in s] + ["SELECT type, name, tbl_name, sql FROM sqlite_temp_schema ORDER BY name;", "SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY name;"]


def script(r, steps):
    s = ["CREATE TABLE t(id INTEGER PRIMARY KEY, a%s, b TEXT%s%s, c INTEGER%s);" % (r.choice(["", " INTEGER"]), r.choice(["", "", " COLLATE NOCASE", " COLLATE RTRIM"]), r.choice(["", " DEFAULT 'dd'", " UNIQUE"]), r.choice(["", " DEFAULT 3"])),
         "CREATE TABLE u(id INTEGER PRIMARY KEY, a INTEGER, b%s, c);" % r.choice(["", "", " COLLATE NOCASE"]), "CREATE TABLE log(n INTEGER PRIMARY KEY, m TEXT);",
         "CREATE VIEW v AS SELECT id, a, b, c FROM t WHERE id < 15;",
         "INSERT INTO t(id, a, b) VALUES (1, 5, 'a'), (2, 10, 'b'), (3, NULL, NULL), (7, 3, 'c'), (9, 28, 'e');", "INSERT INTO u(id, a, b) VALUES (1, 1, 'q'), (2, 8, NULL), (9, 9, 'r');"]
    if r.random() < 0.3:
        s.append("CREATE INDEX ta ON t(a);")
    n = r.randint(1, 5)
    s += [trigger(r, i) for i in range(n)]
    for i in range(steps):
        k = r.random()
        if k < 0.05:
            s.append(r.choice(["BEGIN;", "COMMIT;", "ROLLBACK;", "SAVEPOINT s;", "ROLLBACK TO s;", "RELEASE s;"]))
        elif k < 0.08:
            s.append(aliased(r, trigger(r, n + i)))
        elif k < 0.1:
            s.append("DROP TRIGGER IF EXISTS tr%d;" % r.randint(0, n))
        else:
            s.append(aliased(r, change(r)))
        s += LOOKS
    s.append("SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE type = 'trigger' ORDER BY name;")
    return s


WORDS = ["alpha", "beta", "gamma", "delta", "Alpha", "moon", "sun", "x1", "caf\u00e9"]


def text(r):
    return "NULL" if r.random() < 0.05 else "'%s'" % " ".join(r.choice(WORDS) for _ in range(r.randint(0, 7)))


def content_script(r, steps):
    rid = r.choice(["id", "id", "rowid"])
    s = ["CREATE TABLE docs(id INTEGER PRIMARY KEY, title TEXT, body TEXT, n INT%s);" % r.choice(["", ", UNIQUE(n)"]),
         "INSERT INTO docs VALUES (1, 'one', 'alpha beta', 1), (2, 'two', 'beta moon moon', 2), (5, NULL, 'sun', 5);",
         "CREATE VIRTUAL TABLE f USING fts5(title, body, content='docs'%s);" % r.choice(["", ", content_rowid='%s'" % rid]),
         "INSERT INTO f(f) VALUES ('rebuild');",
         "CREATE TRIGGER ai AFTER INSERT ON docs BEGIN INSERT INTO f(rowid, title, body) VALUES (new.id, new.title, new.body); END;",
         "CREATE TRIGGER ad AFTER DELETE ON docs BEGIN INSERT INTO f(f, rowid, title, body) VALUES ('delete', old.id, old.title, old.body); END;",
         "CREATE TRIGGER au AFTER UPDATE ON docs BEGIN INSERT INTO f(f, rowid, title, body) VALUES ('delete', old.id, old.title, old.body); "
         "INSERT INTO f(rowid, title, body) VALUES (new.id, new.title, new.body); END;"]
    for _ in range(steps):
        k = r.random()
        rows = lambda n: ", ".join("(%s, %s, %s, %d)" % (r.choice([str(r.randint(1, 30)), "NULL", "NULL"]), text(r), text(r), r.randint(1, 60)) for _ in range(n))
        if k < 0.35:
            s.append("INSERT %sINTO docs VALUES %s;" % (r.choice(["", "", "OR IGNORE "]), rows(r.choice([1, 1, 3]))))
        elif k < 0.45:
            s.append("INSERT INTO docs VALUES %s ON CONFLICT(id) DO UPDATE SET body = excluded.body || ' beta';" % rows(2))
        elif k < 0.65:
            s.append("UPDATE docs SET %s WHERE %s;" % (r.choice(["body = " + text(r), "title = " + text(r), "body = body || ' sun'", "id = id + 30, title = 'moved'"]), r.choice(["id = %d" % r.randint(1, 20), "id % 3 = 1", "body LIKE '%moon%'"])))
        elif k < 0.8:
            s.append("DELETE FROM docs WHERE %s;" % r.choice(["id = %d" % r.randint(1, 20), "id % 5 = 0", "title IS NULL"]))
        elif k < 0.9:
            s.append(r.choice(["BEGIN;", "ROLLBACK;", "COMMIT;", "SAVEPOINT s;", "ROLLBACK TO s;"]))
        else:
            s.append("INSERT INTO f(f) VALUES ('%s');" % r.choice(["rebuild", "optimize", "integrity-check"]))
        q = r.choice(WORDS + ["alpha OR sun", "moon NOT beta", "title : one", "al*", '"beta moon"'])
        s.append("SELECT rowid, title, body, highlight(f, 1, '<', '>') FROM f WHERE f MATCH '%s' ORDER BY rowid;" % q)
        s.append("SELECT f.rowid, round(bm25(f), 9), d.n FROM f JOIN docs d ON d.id = f.rowid WHERE f MATCH '%s' ORDER BY 2, 1;" % q)
        s.append("SELECT count(*), sum(rowid) FROM f;")
    return s


LOOKS = ["SELECT changes(), total_changes(), last_insert_rowid();", "SELECT * FROM t ORDER BY id;", "SELECT * FROM u ORDER BY id;", "SELECT * FROM log ORDER BY n;"]
AGAIN = [q.replace("FROM ", "FROM main.") for q in LOOKS[1:] + ["SELECT * FROM docs ORDER BY id;"]]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--steps", type=int, default=25)
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--temp", action="store_true")
    ap.add_argument("--plain", action="store_true", help="without what is a connection's own: changes() and the like (for tools/procs_shell.py)")
    a = ap.parse_args()
    asked = failed = differ = long = 0
    for seed in range(a.seed, a.seed + a.rounds):
        s = (content_script if seed % 4 == 0 and not a.temp else script)(random.Random(seed), a.steps)
        if a.temp:
            s = tempered(random.Random(seed), s)
        if a.plain:
            s = [re.sub(r"\w+\(\) \|\| '/' \|\| total_changes\(\).*?last_insert_rowid\(\)", "0", q) for q in s if q != LOOKS[0]]
        db = sqlite3.connect(":memory:", isolation_level=None)
        with tempfile.TemporaryDirectory() as d:
            path = [os.path.join(d, "t.db")] if a.file else []
            try:
                run = subprocess.run([a.bin, "--json"] + path, input="\n".join(s) + "\n", capture_output=True, text=True, timeout=30)
            except subprocess.TimeoutExpired:  # (triggers that double a table with every row: SQLite takes minutes, too)
                long += 1
                continue
            again = subprocess.run([a.bin, "--json"] + path, input="\n".join(AGAIN) + "\n", capture_output=True, text=True) if a.file else None
        out = run.stdout.splitlines()
        if len(out) != len(s):
            print("seed %d: %d answers for %d statements\n%s" % (seed, len(out), len(s), run.stderr[:1500]))
            differ += 1
        last = ""
        for q, line in zip(s, out):
            asked += 1
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q).fetchall()]
            except sqlite3.Error as e:
                want = str(e)
            same = got.get("rows", []) == want if got["ok"] else isinstance(want, str)
            if same and not got["ok"]:
                failed += 1
                m = got["error"]["message"]
                same = m == want or "constraint failed" in want or "datatype" in want or "no such table" in m and "no such table" in want
            if q not in LOOKS:
                last = q
            if not same:
                differ += 1
                if differ <= 8:
                    print("seed %d: %s\n  after %s\n  minidb %s\n  sqlite %s" % (seed, q, last, line[:700], str(want)[:700]))
                break
        else:
            if again: # what the file has
                if db.in_transaction:
                    db.rollback()
                for q, line in zip(AGAIN, again.stdout.splitlines()):
                    got = json.loads(line)
                    try:
                        want = [list(x) for x in db.execute(q).fetchall()]
                    except sqlite3.Error:
                        want = None # (that script has no such table)
                    if got.get("rows") != want:
                        differ += 1
                        print("seed %d: %s of the file\n  minidb %s\n  sqlite %s" % (seed, q, line[:700], str(want)[:700]))
    print("%d statements, %d fail, %s%d differ" % (asked, failed, "%d scripts left out as endless, " % long if long else "", differ))
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
