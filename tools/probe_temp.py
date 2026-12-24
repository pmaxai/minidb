#!/usr/bin/env python3
"""TEMP tables, views and triggers (temp.c) of two sessions on one file, as two
processes and as two clients of a server: each has its own under the same
names; they stay when the other session commits, makes tables, indexes and
branches, and over USE BRANCH; changing them waits for nobody and writes
nothing to the file; what one session's TEMP trigger does to stored tables
the other sees; after a restart nothing of them is there.

  tools/probe_temp.py [--bin ./minidb]"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

import probe_server

bad = []


class Process:
    def __init__(self, binary, db):
        env = dict(os.environ, MINIDB_BUSY_TIMEOUT="200")
        self.p = subprocess.Popen([binary, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)

    def ask(self, sql):
        self.p.stdin.write((sql + ";\n").encode())
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())

    def close(self):
        self.p.stdin.close()
        if self.p.wait() != 0:
            bad.append(f"exit code {self.p.returncode}")


def expect(how, s, sql, want=None):
    got = s.ask(sql)
    is_ = got.get("rows") if got["ok"] else got["error"]["code"]
    if want is None and got["ok"] or want is not None and is_ == want:
        return
    bad.append(f"{how}: {sql}: {json.dumps(got)[:300]}, wanted {want}")


def run(how, a, b, size):
    def x(s, sql, want=None):
        expect(how, s, sql, want)
    x(a, "CREATE TABLE t(id INTEGER PRIMARY KEY, x)")
    x(a, "INSERT INTO t(x) VALUES (1), (2), (3)")
    for k, s in ((10, a), (20, b)):
        x(s, "CREATE TEMP TABLE m(id INTEGER PRIMARY KEY, x UNIQUE, v VECTOR(2))")
        x(s, "CREATE VECTOR INDEX mv ON m(v) METRIC l2")
        x(s, "CREATE INDEX mx ON m(x)")
        x(s, "CREATE TEMP VIEW w AS SELECT sum(x) AS s FROM m")
        x(s, f"CREATE TEMP TRIGGER g AFTER INSERT ON t BEGIN INSERT INTO m(x) VALUES (new.x + {k}); END")
        x(s, f"INSERT INTO m(x, v) VALUES ({k}, '[{k},0]')")
    # one session writes, the other goes on with what is its own
    x(b, "BEGIN")
    x(b, "UPDATE t SET x = x")
    before = size()
    x(a, "INSERT INTO m(x) SELECT x + 100 FROM t")
    x(a, "UPDATE m SET x = x + 10 WHERE x > 100")
    x(a, "CREATE TEMP TABLE m2 AS SELECT * FROM m")
    x(a, "ALTER TABLE m2 RENAME COLUMN x TO y", "database_busy")  # (it looks at all views and triggers)
    x(a, "DROP TABLE m2")
    x(a, "DELETE FROM m WHERE x = 113")
    x(a, "SELECT s FROM w", [[10 + 111 + 112]])
    x(a, "INSERT INTO t(x) VALUES (4)", "database_busy")
    if size() != before:
        bad.append(f"{how}: the file grew with a TEMP table")
    x(b, "COMMIT")
    # commits of the other one: tables, indexes, a new definition of t
    x(b, "CREATE TABLE n(a)")
    x(b, "INSERT INTO n VALUES (7)")
    x(b, "ALTER TABLE t ADD COLUMN y")
    x(b, "INSERT INTO t(x) VALUES (5)")
    x(b, "SELECT s FROM w", [[20 + 25]])
    x(a, "SELECT a FROM n", [[7]])
    x(a, "SELECT s FROM w", [[233]])
    x(a, "INSERT INTO t(x, y) VALUES (6, 6)")
    x(a, "SELECT s FROM w", [[249]])
    x(b, "SELECT s FROM w", [[45]])
    x(b, "SELECT id FROM m WHERE v IS NOT NULL ORDER BY vec_distance_l2(v, '[0,0]') LIMIT 1", [[1]])
    x(a, "EXPLAIN QUERY PLAN SELECT id FROM m WHERE x = 10")
    x(a, "SELECT name FROM sqlite_schema ORDER BY name", [["n"], ["t"]])
    x(a, "SELECT name FROM sqlite_temp_schema ORDER BY name", [["g"], ["m"], ["mv"], ["mx"], ["sqlite_autoindex_m_1"], ["w"]])
    # a write that fails, or is rolled back, leaves both as they were
    x(a, "BEGIN")
    x(a, "INSERT INTO t(x) VALUES (50)")
    x(a, "DROP TRIGGER g")
    x(a, "INSERT INTO m(x) VALUES (1000)")
    x(a, "ROLLBACK")
    x(a, "SELECT s FROM w", [[249]])
    x(a, "INSERT INTO t(x) VALUES (6)", "unique_violation")
    x(a, "SELECT (SELECT s FROM w), count(*) FROM t", [[249, 5]])
    # branches: a session takes its TEMP objects along
    x(a, "CREATE BRANCH other")
    x(a, "USE BRANCH other")
    x(a, "SELECT s FROM w", [[249]])
    x(a, "INSERT INTO t(x) VALUES (30)")
    x(a, "INSERT INTO m(x) VALUES (1)")
    x(b, "INSERT INTO t(x) VALUES (31)")
    x(a, "SELECT s, (SELECT count(*) FROM t) FROM w", [[290, 6]])
    x(a, "USE BRANCH main")
    x(a, "SELECT s, (SELECT count(*) FROM t) FROM w", [[290, 6]])
    x(a, "SELECT id FROM m WHERE v IS NOT NULL ORDER BY vec_distance_l2(v, '[0,0]') LIMIT 1", [[1]])
    x(b, "DROP BRANCH other")
    # the table a TEMP trigger is on goes, and comes again
    x(b, "DROP TABLE t")
    x(a, "SELECT count(*) FROM sqlite_temp_schema WHERE name = 'g'")
    x(b, "CREATE TABLE t(x)")
    x(a, "SELECT s FROM w", [[290]])
    x(a, "INSERT INTO m(x) VALUES (2)")
    x(a, "PRAGMA integrity_check", [["ok"]])
    # a stored table takes the name of a TEMP one over
    x(b, "DROP TABLE m")
    x(b, "CREATE TABLE m(z)")
    x(b, "INSERT INTO m VALUES (99)")
    x(a, "SELECT * FROM m", [[99]])
    x(a, "INSERT INTO m VALUES (100)")
    x(b, "SELECT count(*) FROM m", [[2]])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", help="(nothing is random here)")
    a = ap.parse_args()
    binary = os.path.abspath(a.bin)
    with tempfile.TemporaryDirectory() as d:
        db = os.path.join(d, "p.db")
        one, two = Process(binary, db), Process(binary, db)
        run("processes", one, two, lambda: os.path.getsize(db))
        one.close(), two.close()
        three = Process(binary, db)
        expect("again", three, "SELECT count(*) FROM sqlite_temp_schema", [[0]])
        expect("again", three, "SELECT name FROM sqlite_schema ORDER BY name", [["m"], ["n"], ["t"]])
        expect("again", three, "PRAGMA integrity_check", [["ok"]])
        three.close()
        db = os.path.join(d, "s.db")
        srv = subprocess.Popen([binary, "serve", db], stdout=subprocess.PIPE, env=dict(os.environ, MINIDB_BUSY_TIMEOUT="200"))
        srv.stdout.readline()
        one, two = probe_server.Client(db + ".sock"), probe_server.Client(db + ".sock")
        run("server", one, two, lambda: os.path.getsize(db))
        one.close(), two.close()
        three = probe_server.Client(db + ".sock")
        expect("another client", three, "SELECT count(*) FROM sqlite_temp_schema", [[0]])
        three.close()
        srv.terminate()
        if srv.wait() != 0:
            bad.append(f"server: exit code {srv.returncode}")
    print(f"{len(bad)} problems")
    for b in bad[:12]:
        print(b)
    return bad != []


if __name__ == "__main__":
    sys.exit(main())
