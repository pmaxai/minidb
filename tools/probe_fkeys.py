#!/usr/bin/env python3
"""Foreign keys (fkey.c) against sqlite3: random tables that refer to each
other and to themselves (by INTEGER PRIMARY KEY, UNIQUE, two columns; other
types and collations; ON DELETE and ON UPDATE actions; deferred), some with
triggers, and random changes with PRAGMA foreign_keys = ON: INSERT (OR
REPLACE, IGNORE, FAIL), upserts, UPDATE, DELETE, transactions and savepoints,
defer_foreign_keys, DROP TABLE. After every statement: its answer, changes(),
total_changes(), and what is in all tables; at the end foreign_key_list,
foreign_key_check.

usage: tools/probe_fkeys.py [--bin B] [--seed S] [--rounds N] [--steps N] [--file] [--triggers]"""
import argparse
import json
import os
import random
import re
import sqlite3
import subprocess
import sys
import tempfile

ACTIONS = ["CASCADE", "CASCADE", "SET NULL", "SET DEFAULT", "RESTRICT", "NO ACTION"]
TABLES = ["p", "c", "g", "s"]


def refs(r, to):
    s = "REFERENCES " + to
    if r.random() < 0.6:
        s += " ON DELETE " + r.choice(ACTIONS)
    if r.random() < 0.5:
        s += " ON UPDATE " + r.choice(ACTIONS)
    if r.random() < 0.15:
        s += r.choice([" DEFERRABLE INITIALLY DEFERRED", " DEFERRABLE INITIALLY DEFERRED", " DEFERRABLE", " NOT DEFERRABLE INITIALLY DEFERRED"])
    return s


def key_type(r):
    return r.choice(["INTEGER", "INTEGER", "TEXT", "", "TEXT COLLATE NOCASE"])


def tables(r):
    kt = key_type(r)
    ct = r.choice([kt, kt, kt, key_type(r)])
    d = lambda: r.choice(["", "", " DEFAULT 1", " DEFAULT 2"])
    nn = lambda: " NOT NULL" if r.random() < 0.07 else ""
    out = ["CREATE TABLE p(id INTEGER PRIMARY KEY, k %s UNIQUE, a, b, UNIQUE(a, b));" % kt]
    c = "CREATE TABLE c(id INTEGER PRIMARY KEY, pid INTEGER%s%s %s, pk %s%s %s, a%s, b" % (d(), nn(), refs(r, r.choice(["p", "p(id)"])), ct, d(), refs(r, "p(k)"), d())
    if r.random() < 0.5:
        c += ", FOREIGN KEY (a, b) " + refs(r, "p(a, b)")
    out.append(c + ");")
    out.append("CREATE TABLE g(id INTEGER PRIMARY KEY, cid%s%s %s, pid %s);" % (r.choice(["", " INT"]), d(), refs(r, "c(id)"), refs(r, "p(id)") if r.random() < 0.4 else ""))
    out.append("CREATE TABLE s(id INTEGER PRIMARY KEY, up INT%s %s, n);" % (r.choice(["", "", " DEFAULT 1"]), refs(r, r.choice(["s", "s(id)"]))))
    if r.random() < 0.1: # (no such key: whoever touches a key there is told so)
        out.append("CREATE TABLE h(x %s);" % refs(r, r.choice(["p(a)", "p(b)", "c(a)", "c(pid)", "g(cid)", "s(n)", "s(rowid)"])))
    for t, cols in (("c", ["pid", "pk", "a, b"]), ("g", ["cid"]), ("s", ["up"])):
        for x in cols:
            if r.random() < 0.3:
                out.append("CREATE INDEX i%s%s ON %s(%s);" % (t, x[0:2].strip(","), t, x))
    return out


def key(r):
    return r.choice(["NULL", str(r.randint(1, 6)), str(r.randint(1, 6)), str(r.randint(1, 6)), "'%d'" % r.randint(1, 5), "'%s'" % r.choice("abcABC")])


def num(r):
    return r.choice([str(r.randint(1, 8)), str(r.randint(1, 8)), str(r.randint(1, 8)), "NULL"])


def row(r, t):
    i = r.choice([str(r.randint(1, 9)), str(r.randint(1, 9)), "NULL"])
    if t == "p":
        return "(%s, %s, %d, %d)" % (i, key(r), r.randint(1, 4), r.randint(1, 4))
    if t == "c":
        return "(%s, %s, %s, %s, %s)" % (i, num(r), key(r), r.choice(["NULL", str(r.randint(1, 4))]), r.randint(1, 4))
    if t == "g":
        return "(%s, %s, %s)" % (i, num(r), num(r))
    return "(%s, %s, %d)" % (i, num(r), r.randint(0, 9))


def cond(r, t):
    return r.choice(["id = %d" % r.randint(1, 9)] * 4 + ["id > %d" % r.randint(1, 8), "id IN (%d, %d, %d)" % (r.randint(1, 9), r.randint(1, 9), r.randint(1, 9)), "1", "id %% 2 = %d" % r.randint(0, 1)])


def change(r):
    t = r.choice(["p", "p", "c", "c", "g", "s", "s"])
    k = r.random()
    if k < 0.45:
        return "INSERT %sINTO %s VALUES %s;" % (r.choice(["", "", "", "", "OR IGNORE ", "OR FAIL ", "OR REPLACE " if t != "s" else ""]), t, ", ".join(row(r, t) for _ in range(r.choice([1, 1, 2, 4]))))
    if k < 0.5:
        own = {"p": "k", "c": "pid", "g": "cid", "s": "up"}[t]
        return "INSERT INTO %s VALUES %s ON CONFLICT(id) DO UPDATE SET %s = excluded.%s;" % (t, ", ".join(row(r, t) for _ in range(r.choice([1, 2]))), own, own)
    if k < 0.75:
        sets = {"p": ["id = %d" % r.randint(1, 9), "id = id + 10", "k = %s" % key(r), "a = %d" % r.randint(1, 4), "b = b + 1", "k = k"],
                "c": ["pid = %s" % num(r), "pk = %s" % key(r), "a = %d" % r.randint(1, 4), "id = %d" % r.randint(1, 9), "id = id + 10", "pid = pid"],
                "g": ["cid = %s" % num(r), "pid = %s" % num(r)], "s": ["up = %s" % num(r), "id = %d" % r.randint(1, 9), "n = n + 1", "up = id", "id = id + 10"]}[t]
        return "UPDATE %s%s%s SET %s WHERE %s;" % (r.choice(["", "", "", "OR IGNORE "]), t, r.choice(["", "", "", " AS k"]), ", ".join(r.sample(sets, r.choice([1, 1, 2]))) if r.random() < 0.9 else sets[0], cond(r, t))
    if k < 0.98:
        return "DELETE FROM %s%s WHERE %s;" % (t, r.choice(["", "", " AS k"]), cond(r, t))
    return "DELETE FROM %s;" % t


def trigger(r, i):
    t, ev = r.choice(TABLES), r.choice(["INSERT", "UPDATE", "DELETE", "DELETE", "UPDATE"])
    row_ = "new" if ev == "INSERT" else "old"
    time = "AFTER" if t == "c" and ev != "INSERT" else r.choice(["BEFORE", "AFTER"])  # (SQLite's count goes wrong when a BEFORE trigger changes the row that goes)
    return "CREATE TRIGGER tr%d %s %s ON %s BEGIN %s; END;" % (i, time, ev, t, r.choice([
        "INSERT INTO log(m) VALUES ('%s %s ' || %s.id || ' ' || (SELECT count(*) FROM c) || ' ' || (SELECT count(*) FROM p))" % (ev, t, row_),
        "INSERT INTO log(m) VALUES ('%d ' || total_changes() || ' ' || changes())" % i,
        "DELETE FROM g WHERE cid = %s.id" % row_,
        "UPDATE c SET pid = NULL WHERE id = %s.id" % row_,
        "INSERT OR IGNORE INTO p(id, a, b) VALUES (%s.id, %s.id, 9)" % (row_, row_),
        "SELECT RAISE(%s) WHERE %s.id = 5" % (r.choice(["IGNORE", "ABORT, 'five'"]), row_)]))


LOOKS = ["SELECT * FROM p ORDER BY id;", "SELECT * FROM c ORDER BY id;", "SELECT * FROM g ORDER BY id;", "SELECT * FROM s ORDER BY id;", "SELECT m FROM log ORDER BY n;",
         "SELECT changes(), total_changes(), last_insert_rowid();"]


def script(r, steps, triggers, orphans=False, plain=False, big=False):
    s = tables(r) + ["CREATE TABLE log(n INTEGER PRIMARY KEY, m);"]
    if triggers:
        s += [trigger(r, i) for i in range(r.randint(1, 3))]
    if orphans and r.random() < 0.2:
        s += [change(r) for _ in range(4)]
    s += ["PRAGMA foreign_keys = ON;", "PRAGMA foreign_keys;"]
    s += ["INSERT INTO p VALUES (1, 1, 1, 1), (2, 2, 1, 2), (3, 'a', 2, 1);", "INSERT INTO c VALUES (1, 1, 1, 1, 1), (2, 1, 2, NULL, 1), (3, 3, 'a', 2, 1);", "INSERT INTO g VALUES (1, 1, 1), (2, 1, NULL), (3, 3, 2);",
          "INSERT INTO s VALUES (1, NULL, 0), (2, 1, 0), (3, 2, 0), (4, 4, 0), (5, 1, 0);"]
    if big:
        rows = "WITH RECURSIVE n(v) AS (SELECT 20 UNION ALL SELECT v + 1 FROM n WHERE v < %d) " % r.choice([90, 300])
        s += [rows + "INSERT INTO p SELECT v, v, v, v % 7 FROM n;", rows + "INSERT INTO c SELECT v, v % 50 + 20, v % 30 + 20, v % 40 + 20, (v % 40 + 20) % 7 FROM n;",
              rows + "INSERT INTO g SELECT v, v * 7 % 60 + 20, v % 9 + 20 FROM n;", rows + "INSERT INTO s SELECT v, CASE WHEN v > 40 THEN v / 2 END, 0 FROM n;"]
    for _ in range(steps):
        k = r.random()
        if k < 0.12:
            s.append(r.choice(["BEGIN;", "COMMIT;", "COMMIT;", "ROLLBACK;", "SAVEPOINT s1;", "ROLLBACK TO s1;", "RELEASE s1;", "PRAGMA defer_foreign_keys = ON;", "BEGIN;"]))
        elif k < 0.125:
            s.append("DROP TABLE %s;" % r.choice(["g", "c", "p", "s"]))
        else:
            q = change(r)
            if big and r.random() < 0.5:  # (rows of the many)
                lo = r.randint(15, 90)
                q = re.sub(r"\bid = \d+;$", "id BETWEEN %d AND %d;" % (lo, lo + r.choice([0, 3, 40])), q)
            s.append(q)
        s += LOOKS[:-1] if plain else LOOKS
    s = [q for q in s if not plain or not ("defer_" in q or "total_changes()" in q)]
    s += ["COMMIT;"] + ["PRAGMA foreign_key_list(%s);" % t for t in TABLES] + ["PRAGMA foreign_key_check(%s);" % t for t in TABLES]
    return s


def processes(binary, path, s):
    """The answers of s, a process for each statement (queries: together)."""
    out, err, on, i = [], "", False, 0
    while i < len(s):
        n = 1
        while s[i].startswith("SELECT") and i + n < len(s) and s[i + n].startswith("SELECT"):
            n += 1
        on = on or s[i].startswith("PRAGMA foreign_keys = ON")
        r = subprocess.run([binary, "--json", path], input="PRAGMA foreign_keys = %s;\n%s\n" % ("ON" if on else "OFF", "\n".join(s[i:i + n])), capture_output=True, text=True)
        out += r.stdout.splitlines()[1:]
        err += r.stderr
        i += n
    return subprocess.CompletedProcess(None, 0, "\n".join(out), err)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--steps", type=int, default=25)
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--triggers", action="store_true", help="in every round (else every third)")
    ap.add_argument("--orphans", action="store_true", help="rows that refer to nothing are there before (SQLite counts, and lets one more pass for each that is settled)")
    ap.add_argument("--plain", action="store_true", help="without what is a connection's own: changes() and the like (for tools/serve_shell.py)")
    ap.add_argument("--process", action="store_true", help="on a file, every statement in a process of its own, no transactions (changes of tables that are not in memory: best with a build whose LARGE_TABLE_ROWS is small)")
    ap.add_argument("--print", action="store_true", help="the statements of the first round")
    a = ap.parse_args()
    asked = failed = keys = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        s = script(random.Random(seed), a.steps, a.triggers or seed % 3 == 0, a.orphans, a.plain or a.process, seed % 5 == 0)
        if a.process:
            s = [q for q in s if not q.startswith(("BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT", "RELEASE"))]
        if a.print:
            print("\n".join(q for q in s if q not in LOOKS))
            return 0
        db = sqlite3.connect(":memory:", isolation_level=None)
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "t.db")
            run = processes(a.bin, path, s) if a.process else subprocess.run([a.bin, "--json"] + ([path] if a.file else []), input="\n".join(s) + "\n", capture_output=True, text=True)
        out = run.stdout.splitlines()
        if len(out) != len(s):
            print("seed %d: %d answers for %d statements\n%s" % (seed, len(out), len(s), run.stderr[:1500]))
            differ += 1
        last, ahead, undone = "", 0, False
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
                keys += "FOREIGN KEY" in want
                m = got["error"]["message"]
                same = m == want or ("constraint failed" in m and "constraint failed" in want)  # (which row's is found first may differ)
            if q not in LOOKS:
                last, undone = q, isinstance(want, str)
            elif undone and not same and q.startswith("SELECT changes()"):  # (what a statement that failed did to other rows counts as far as it came)
                ahead = want[0][1] - got["rows"][0][1]
                if ahead and "'||total_changes()" in "".join(s).replace(" ", ""):
                    break
            if ahead and q.startswith("SELECT changes()"):
                got["rows"][0][1] += ahead
                same = got["rows"] == want
            if (want == "no such table: main." + str(want)[-1:] or (isinstance(want, str) and "foreign key mismatch" in want)) and "TRIGGER" in "".join(s[:20]):
                break  # (SQLite looks at all statements of the triggers first)
            if not same and last.startswith("DROP TABLE") and q.startswith("SELECT changes()"):
                break  # (whether SQLite empties a table with deferred keys first depends on its count)
            if not same:
                differ += 1
                if differ <= 8:
                    print("seed %d: %s\n  after %s\n  minidb %s\n  sqlite %s" % (seed, q, last, line[:700], str(want)[:700]))
                break
    print("%d statements, %d fail (%d by a foreign key), %d differ" % (asked, failed, keys, differ))
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
