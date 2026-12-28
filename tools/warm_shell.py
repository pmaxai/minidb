#!/usr/bin/env python3
"""A stand-in for `minidb --json` that asks each table some questions of its
own before the first query after a change, and leaves their answers out: joins
that make minidb add an index of its own for every column, and conditions
that make copies of the columns. What the script asks then goes through these
indexes and copies, which SQLite does not have, and must give the same rows
in the same order:

    MINIDB_BIN=./minidb python3 tests/run.py --bin tools/warm_shell.py
    MINIDB_BIN=./minidb tools/probe_mixed.py --bin tools/warm_shell.py

Best with a program that uses them for small tables, too (tools/few_rows.sh).
Python's sqlite3 runs the script as well, to know its tables; a script that
does not come out even (comments, statements that print nothing) is run as
it is.
"""
import os
import re
import sqlite3
import subprocess
import sys

BIN = os.environ.get("MINIDB_BIN") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "minidb")
QUERY = re.compile(r"\s*(SELECT|WITH|VALUES)\b", re.I)
CHANGE = re.compile(r"\s*(CREATE|INSERT|REPLACE|UPDATE|DELETE|ALTER|DROP|ROLLBACK|WITH)\b", re.I)


def statements(sql):
    out, cur = [], ""
    for piece in re.split(r"(;)", sql):
        cur += piece
        if piece == ";" and sqlite3.complete_statement(cur):
            out.append(cur)
            cur = ""
    return out, cur


def questions(db):
    out = []
    try:
        names = db.execute("SELECT name, sql FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite%'").fetchall()
        for name, sql in names[:6]:
            if re.match(r"\s*CREATE\s+VIRTUAL", sql or "", re.I) or any(name.startswith(n + "_") for n, s in names if s and "VIRTUAL" in s.upper()):
                continue
            for col in [c for c in db.execute('PRAGMA table_xinfo("%s")' % name) if not c[2].upper().startswith("VECTOR")][:8]:
                t, c = '"%s"' % name, '"%s"' % col[1]
                out += ["SELECT count(*) FROM (SELECT * FROM %s LIMIT 30) x JOIN %s y ON y.%s = x.%s;" % (t, t, c, c), "SELECT count(*) FROM %s WHERE %s > 1;" % (t, c)]
    except sqlite3.Error:
        pass
    return out


def main():
    sys.stdin.reconfigure(errors="surrogateescape")
    sys.stdout.reconfigure(errors="surrogateescape")
    sql = sys.stdin.read()
    run = lambda s: subprocess.run([BIN] + sys.argv[1:], input=s, capture_output=True, text=True, errors="surrogateescape")
    db = sqlite3.connect(":memory:", isolation_level=None)
    parts, rest = statements(sql)
    script, own, dirty = [], [], False
    for s in parts:
        if QUERY.match(s) and dirty:
            for q in questions(db):
                script.append(q)
                own.append(False)
            dirty = False
        script.append(s)
        own.append(True)
        dirty = dirty or bool(CHANGE.match(s))
        if not QUERY.match(s) or CHANGE.match(s):
            try:
                db.execute(s).fetchmany(1)
            except (sqlite3.Error, sqlite3.Warning, ValueError):  # (UnicodeEncodeError is one)
                pass
    r = run("\n".join(script) + rest)
    lines = r.stdout.splitlines()
    if len(lines) != len(script) or r.returncode < 0:
        if r.returncode < 0:
            sys.stderr.write(r.stderr)
            print("\n".join(lines))
            return 3
        r = run(sql)
        sys.stdout.write(r.stdout)
        return r.returncode
    for keep, line in zip(own, lines):
        if keep:
            print(line)
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
