#!/usr/bin/env python3
"""Statements that wait in the input commit together (src/commits.h):

- random scripts sent in one piece (INSERT, UPDATE, DELETE that work and
  that fail, OR ROLLBACK / FAIL / REPLACE, upserts, RETURNING, SELECTs,
  transactions, savepoints, schema changes, branches, broken SQL) must
  give the same lines and the same file as with MINIDB_COMMITS=single;
- kill -9 while a script of single-row changes runs: the file holds the
  changes of the first m statements, m at least the number of lines seen;
- several processes that send such scripts to one file at once: nothing
  is lost, nobody gets database_busy;
- a file system that gets full: a statement whose line says ok is there.
  (root only, a small tmpfs)

With --big the scripts also hold statements of many rows (some thousand
rows by generate_series or in one VALUES list of up to 300 KB, 1-20 ms
each), which method wide lets wait in a group, and the kills hit such
groups. --method names the method to compare with single (default: the
program's default).

usage: tools/probe_commit_groups.py [--bin B] [--seed S] [--rounds N] [--big] [--method M]
Exit 1 on a problem."""
import argparse
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
problems = []


def run(binary, db, sql, **env):
    p = subprocess.run([binary, "--json", db], input=sql.encode(), capture_output=True, env=dict(os.environ, **env))
    if p.returncode != 0:
        problems.append("exit code %d: %s" % (p.returncode, p.stderr.decode()[:2000]))
    return p.stdout.decode().splitlines()


def statement(r, k):
    t = r.choice(["a", "a", "a", "b", "s"])
    i = r.randint(1, 60)
    v = r.choice(["%d" % r.randint(0, 40), "NULL", "'x%d'" % r.randint(0, 9), "abs(%d)" % -i])
    kind = r.random()
    if kind < 0.45:
        how = r.choice(["INSERT INTO"] * 4 + ["INSERT OR IGNORE INTO", "INSERT OR REPLACE INTO", "REPLACE INTO", "INSERT OR ROLLBACK INTO", "INSERT OR FAIL INTO"])
        rows = ", ".join("(%s, %s, %d)" % (r.choice(["NULL", str(r.randint(1, 400))]), v, r.randint(-1, 30)) for _ in range(r.choice([1, 1, 1, 3])))
        end = r.choice([""] * 5 + [" RETURNING id, u", " ON CONFLICT DO NOTHING"])
        return "%s %s (id, v, u) VALUES %s%s" % (how, t, rows, end)
    if kind < 0.62:
        return "UPDATE %s%s SET v = %s%s WHERE %s" % (r.choice(["", "", "OR IGNORE ", "OR ROLLBACK ", "OR FAIL "]), t, v, r.choice(["", ", u = u + 1", ", id = id + 1"]), r.choice(["id = %d" % i, "id < %d" % i, "u = %d" % (i % 30), "1"]))
    if kind < 0.72:
        return "DELETE FROM %s WHERE %s%s" % (t, r.choice(["id = %d" % i, "u > %d" % (i // 2)]), r.choice(["", " RETURNING *"]))
    if kind < 0.80:
        return r.choice(["SELECT count(*), sum(u) FROM %s" % t, "SELECT changes(), total_changes(), last_insert_rowid()", "SELECT * FROM a ORDER BY id LIMIT 3"])
    if kind < 0.84:
        return "INSERT INTO %s (v, u) SELECT v, NULL FROM a LIMIT 3" % t
    return r.choice(["INSERT INTO nowhere VALUES (1)", "INSERT INTO a VALUES (1", "UPDATE a SET nothing = 1", "BEGIN", "COMMIT", "COMMIT", "ROLLBACK",
                     "SAVEPOINT p", "RELEASE p", "ROLLBACK TO p", "CREATE TABLE IF NOT EXISTS n%d (x)" % (k % 5), "INSERT INTO n%d VALUES (%d)" % (k % 5, i),
                     "DROP TABLE IF EXISTS n%d" % (k % 5), "CREATE INDEX IF NOT EXISTS a_v ON a (v)", "DROP INDEX IF EXISTS a_v", "PRAGMA integrity_check",
                     "CREATE BRANCH b%d" % (k % 4), "USE BRANCH b%d" % (k % 4), "USE BRANCH main", "WITH w AS (SELECT 7 AS q) INSERT INTO b (v) SELECT q FROM w",
                     "EXPLAIN QUERY PLAN DELETE FROM a", "-- nothing\nINSERT INTO b (v) VALUES ('after; a comment')", "/* c */ UPDATE b SET v = 1 WHERE id = 1"])


def big_statement(r, k):
    """One that changes many rows (b has no rule that the rows of another statement could break; a has)."""
    kind, n = r.random(), r.choice([50, 400, 3000, 12000])
    if kind < 0.35:
        return "INSERT INTO b (v, u) SELECT 'g' || value, value %% 97 FROM generate_series(1, %d)" % n
    if kind < 0.6:
        return "INSERT INTO b (v, u) VALUES " + ", ".join("('%s', %d)" % ("y" * r.choice([3, 40]) + str(i), i % 89) for i in range(n // 2))
    if kind < 0.7:
        return "UPDATE b SET u = u + 1 WHERE id %% %d = %d" % (r.choice([2, 7, 31]), k % 2)
    if kind < 0.8:
        return "DELETE FROM b WHERE id %% %d = 1" % r.choice([3, 11, 50])
    if kind < 0.9: # (fails for most rows it would add: u is UNIQUE)
        return "INSERT %sINTO a (v, u) SELECT 'h', value FROM generate_series(%d, %d)" % (r.choice(["", "OR IGNORE "]), r.randint(0, 60), r.randint(40, 900))
    return "INSERT INTO b (v) SELECT v FROM b WHERE id %% 9 = %d LIMIT %d" % (k % 9, n)


SETUP = """CREATE TABLE a (id INTEGER PRIMARY KEY, v, u INT UNIQUE CHECK (u >= 0));
CREATE TABLE b (id INTEGER PRIMARY KEY AUTOINCREMENT, v TEXT NOT NULL DEFAULT 'd', u INT);
CREATE TABLE s (id INTEGER PRIMARY KEY, v INT UNIQUE ON CONFLICT ROLLBACK, u REAL) STRICT;
"""
LOOK = "SELECT * FROM a ORDER BY id; SELECT * FROM b ORDER BY id; SELECT * FROM s ORDER BY id; SELECT name, sql FROM minidb_schema ORDER BY name; SELECT name FROM minidb_branches; PRAGMA integrity_check;"


def same_as_single(binary, tmp, seed, method, big):
    r = random.Random(seed)
    sep = r.choice([";\n", ";", "; "])
    share = r.choice([0.05, 0.3, 0.9]) if big else 0
    sql = SETUP + sep.join(big_statement(r, k) if r.random() < share else statement(r, k) for k in range(r.choice([30, 200, 600] if not big else [20, 60, 150]))) + ";\n"
    got = []
    for method in (method, "single"):
        db = os.path.join(tmp, method + ".db")
        if os.path.exists(db):
            os.unlink(db)
        got.append((run(binary, db, sql, MINIDB_COMMITS=method), run(binary, db, LOOK)))
    if got[0] != got[1]:
        a, b = got[0][0] + got[0][1], got[1][0] + got[1][1]
        k = next((k for k in range(min(len(a), len(b))) if a[k] != b[k]), min(len(a), len(b)))
        with open("/tmp/commit_groups_%d.sql" % seed, "w") as f:
            f.write(sql)
        problems.append("seed %d: line %d differs (/tmp/commit_groups_%d.sql)\n  %s %s\n  single  %s" % (seed, k + 1, seed, method, str(a[k:k + 1])[:300], str(b[k:k + 1])[:300]))
    return len(got[0][0])


def killed(binary, tmp, seed):
    r = random.Random(seed)
    db = os.path.join(tmp, "kill.db")
    if os.path.exists(db):
        os.unlink(db)
    run(binary, db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); CREATE TABLE n (id INTEGER PRIMARY KEY, k INT); INSERT INTO n VALUES (1, 0);")
    seen = done = 0
    for _ in range(6):
        sql = []
        for k in range(done + 1, done + 3000): # odd: a row, even: the counter
            sql.append("INSERT INTO t VALUES (%d, 'row %d');" % (k, k) if k % 2 else "UPDATE n SET k = %d WHERE id = 1;" % k)
        p = subprocess.Popen([binary, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        os.set_blocking(p.stdin.fileno(), False)
        text = "\n".join(sql).encode() + b"\n"
        try:
            p.stdin.write(text[:60000 - 60000 % 64])
            p.stdin.flush()
        except BlockingIOError:
            pass
        want, lines = r.randint(1, 1200), 0
        while lines < want and p.stdout.readline():
            lines += 1
        time.sleep(r.choice([0, 0, 0.0003, 0.002]))
        p.kill()
        lines += len([x for x in p.stdout.read().split(b"\n") if x.endswith(b"}")])
        p.wait()
        seen = done + lines
        rows = [json.loads(x) for x in run(binary, db, "SELECT count(*), max(id) FROM t; SELECT k FROM n; PRAGMA integrity_check;")]
        n, last = rows[0]["rows"][0]
        k = rows[1]["rows"][0][0]
        done = max(last or 0, k)
        if done < seen or abs((last or 0) - k) > 1 or n != (done + 1) // 2 or rows[2]["rows"] != [["ok"]]:
            problems.append("kill, seed %d: %d lines seen, but %s" % (seed, seen, rows))
            return


def killed_big(binary, tmp, seed):
    """kill -9 while statements of 2,000 rows each run (odd: rows k * 10000 + 1 …, even: the counter): the file
    holds the first m statements whole, m at least the number of lines seen."""
    r = random.Random(seed)
    db = os.path.join(tmp, "killbig.db")
    if os.path.exists(db):
        os.unlink(db)
    run(binary, db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); CREATE TABLE n (id INTEGER PRIMARY KEY, k INT); INSERT INTO n VALUES (1, 0);")
    per, done = r.choice([300, 2000, 6000]), 0
    for _ in range(4):
        sql = []
        for k in range(done + 1, done + 120):
            sql.append("INSERT INTO t SELECT %d + value, 'row' FROM generate_series(1, %d);" % (k * 10000, per) if k % 2 else "UPDATE n SET k = %d WHERE id = 1;" % k)
        p = subprocess.Popen([binary, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        p.stdin.write("\n".join(sql).encode() + b"\n")
        p.stdin.flush()
        want, lines = r.randint(1, 100), 0
        while lines < want and p.stdout.readline():
            lines += 1
        time.sleep(r.choice([0, 0, 0.0003, 0.002, 0.01]))
        p.kill()
        lines += len([x for x in p.stdout.read().split(b"\n") if x.endswith(b"}")])
        p.wait()
        seen = done + lines
        rows = [json.loads(x) for x in run(binary, db, "SELECT count(*), max(id) / 10000, count(DISTINCT id / 10000), min(c) FROM (SELECT id, count(*) OVER (PARTITION BY id / 10000) AS c FROM t); SELECT k FROM n; PRAGMA integrity_check;")]
        n, last, groups, least = rows[0]["rows"][0]
        k = rows[1]["rows"][0][0]
        done = max(last or 0, k)
        whole = n == per * groups and (least or per) == per and groups == (done + 1) // 2
        if done < seen or abs((last or 0) - k) > 1 or not whole or rows[2]["rows"] != [["ok"]]:
            problems.append("kill of big statements, seed %d: %d lines seen, %d rows a statement, but %s" % (seed, seen, per, rows))
            return


def together(binary, tmp, seed, per=1):
    db = os.path.join(tmp, "many.db")
    if os.path.exists(db):
        os.unlink(db)
    run(binary, db, "CREATE TABLE t (id INTEGER PRIMARY KEY, who INT); CREATE TABLE n (id INTEGER PRIMARY KEY, k INT); INSERT INTO n VALUES (1, 0);")
    ps, times = [], 1500 if per == 1 else 150
    for who in range(3):
        row = "INSERT INTO t (who) VALUES (%d);" % who if per == 1 else "INSERT INTO t (who) SELECT %d FROM generate_series(1, %d);" % (who, per)
        sql = "".join(row + "\nUPDATE n SET k = k + 1 WHERE id = 1;\n" for _ in range(times))
        f = open(os.path.join(tmp, "in%d" % who), "w+")
        f.write(sql)
        f.seek(0)
        ps.append(subprocess.Popen([binary, "--json", db], stdin=f, stdout=subprocess.PIPE))
    for who, p in enumerate(ps):
        bad = [x for x in p.stdout.read().splitlines() if b'"ok": true' not in x]
        if p.wait() != 0 or bad:
            problems.append("process %d of several: exit code %s, %d failed, %s" % (who, p.returncode, len(bad), bad[:1]))
    got = run(binary, db, "SELECT who, count(*) FROM t GROUP BY who; SELECT k FROM n;")
    if [json.loads(x)["rows"] for x in got] != [[[0, times * per], [1, times * per], [2, times * per]], [[3 * times]]]:
        problems.append("several processes: %s" % got)


def full(binary, seed):
    if os.geteuid() != 0:
        return False
    d = tempfile.mkdtemp(prefix="minidb-full-")
    if subprocess.run(["mount", "-t", "tmpfs", "-o", "size=%dk" % random.Random(seed).choice([600, 900, 1400]), "none", d]).returncode != 0:
        os.rmdir(d)
        return False
    try:
        db = os.path.join(d, "f.db")
        run(binary, db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);")
        lines = run(binary, db, "".join("INSERT INTO t VALUES (%d, '%s');\n" % (k, "x" * 90) for k in range(20000)))
        said = {k for k, x in enumerate(lines) if '"ok": true' in x}
        have = {x[0] for x in json.loads(run(binary, db, "SELECT id FROM t;")[0])["rows"]}
        if len(lines) != 20000 or said != have or len(said) == 20000:
            problems.append("full disk: %d lines, %d ok, %d rows, %s" % (len(lines), len(said), len(have), [lines[k] for k in sorted(said ^ have)[:2]]))
    finally:
        subprocess.run(["umount", d])
        os.rmdir(d)
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--big", action="store_true")
    ap.add_argument("--method")
    a = ap.parse_args()
    binary = os.path.abspath(a.bin)
    method = a.method or json.loads(subprocess.run([binary, "--json"], input=b"SELECT name FROM minidb_methods WHERE area = 'commits' AND is_default;",
                                                   capture_output=True).stdout)["rows"][0][0]
    os.environ["MINIDB_COMMITS"] = method
    tmp = tempfile.mkdtemp(prefix="minidb-groups-")
    lines = 0
    for seed in range(a.seed, a.seed + a.rounds):
        lines += same_as_single(binary, tmp, seed, method, a.big)
        if seed % 5 == 0:
            (killed_big if a.big else killed)(binary, tmp, seed)
        if seed % 20 == 0:
            together(binary, tmp, seed, 2000 if a.big else 1)
        if len(problems) > 5:
            break
    disk = full(binary, a.seed)
    shutil.rmtree(tmp)
    print("%s%s: %d rounds, %d lines, full disk %s, %d problems" % (method, ", big statements" if a.big else "", a.rounds, lines, "tried" if disk else "skipped", len(problems)))
    for p in problems[:5]:
        print(p)
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
