#!/usr/bin/env python3
"""A stand-in for `minidb --json` whose tables have no column for their rowid:
CREATE TABLE t(id INTEGER PRIMARY KEY, a, b) becomes t(a, b), INSERT INTO t
VALUES names the rowid, and every other `id` is `rowid`. Queries then take
other paths than with a column that has a number, and any probe tries them:

    MINIDB_BIN=./minidb MINIDB_NO_ID_LOG=/tmp/rowids tools/probe_end_rows.py --bin tools/no_id_shell.py

What the probe itself says may be wrong then (SELECT * has a column less, a
foreign key may find no parent). So the statements as they are now also run in
sqlite3, and each answer that is not the same goes to the log as a line of
JSON: the statement, both answers, and what came before it. Left out: rows in
another order, or others with LIMIT, of tables over 4096 rows; searches.
"""
import json
import os
import re
import sqlite3
import subprocess
import sys
import time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BIN = os.environ.get("MINIDB_BIN") or os.path.join(ROOT, "minidb")
LOG = os.environ.get("MINIDB_NO_ID_LOG")
CREATE = re.compile(r"(CREATE\s+(?:TEMP\s+)?TABLE\s+(?:IF NOT EXISTS\s+)?(\w+)\s*\()\s*id\s+INTEGER\s+PRIMARY\s+KEY\s*,\s*", re.I)
WHOLE = re.compile(r"(INSERT\s+(?:OR\s+\w+\s+)?INTO\s+(\w+))\s*(?=VALUES|SELECT|WITH)", re.I)
ALONE = re.compile(r"MATCH|vec_|embed|fts|random|now", re.I)


def columns(sql, at):
    """The names of the columns that are defined from there on."""
    depth, names, start = 0, [], at
    for i in range(at, len(sql)):
        c = sql[i]
        if c == "(":
            depth += 1
        elif c in ",)" and depth == 0:
            w = sql[start:i].split()
            if w and w[0].upper() not in ("PRIMARY", "UNIQUE", "CHECK", "FOREIGN", "CONSTRAINT") and not re.search(r"GENERATED|\bAS\s*\(", sql[start:i], re.I):
                names.append(w[0])
            start = i + 1
            if c == ")":
                return names
        elif c == ")":
            depth -= 1
    return names


def rewrite(sql, tables):
    parts = re.split(r"('(?:[^']|'')*')", sql)
    for i in range(0, len(parts), 2):
        parts[i] = re.sub(r"\bid\b", "rowid", parts[i])
    out = re.sub(r"\browid(\s+INTEGER\s+PRIMARY\s+KEY)", r"id\1", "".join(parts), flags=re.I)
    while m := CREATE.search(out):
        out = out[:m.start()] + m.group(1) + out[m.end():]
        tables[m.group(2).lower()] = columns(out, m.start() + len(m.group(1)))
    named = lambda m: f"{m.group(1)}(rowid, {', '.join(tables[m.group(2).lower()])}) " if m.group(2).lower() in tables else m.group(0)
    return WHOLE.sub(named, out)


def statements(sql):
    out, now = [], ""
    for part in re.split("(;)", sql):
        now += part
        if part == ";" and sqlite3.complete_statement(now):
            out.append(now.strip())
            now = ""
    return out + ([now.strip()] if now.strip() else [])


def plain(v):
    if isinstance(v, bytes):
        return {"blob": v.hex()}
    return float(f"{v:.12g}") if isinstance(v, float) else v


def any_large(lite):
    names = [n for n, in lite.execute("SELECT name FROM sqlite_schema WHERE type = 'table'")]
    return any(lite.execute(f"SELECT count(*) FROM {n}").fetchone()[0] > 4096 for n in names)


def compare(sql, lines, lite, log):
    before, start = [], time.time()
    for q, line in zip(sql, lines):
        if time.time() - start > 20:
            return
        got = json.loads(line)
        try:
            want = [[plain(v) for v in r] for r in lite.execute(q)]
        except (sqlite3.Error, sqlite3.Warning) as e:
            want = str(e)
        rows = [[plain(v) for v in r] for r in got.get("rows", [])] if got["ok"] else None
        if got["ok"] == isinstance(want, str) or ("rows" in got and rows != want):
            kind = "error" if got["ok"] == isinstance(want, str) else "order" if sorted(map(repr, rows)) == sorted(map(repr, want)) else "rows"
            if kind == "error" or not any_large(lite) or ("ORDER BY" in q and "LIMIT" not in q) or (kind == "rows" and "LIMIT" not in q):
                log.write(json.dumps({"kind": kind, "q": q, "minidb": line[:600], "sqlite": str(want)[:600], "before": before}) + "\n")
        if not re.match(r"SELECT|WITH|VALUES", q):
            before.append(q)


def database(args):
    """The database file in minidb's arguments, in a list; [] if there is none (a value of an option is none)."""
    out, value = [], False
    for x in args:
        if not value and not x.startswith("-") and x != "serve":
            out.append(x)
        value = x in ("--branch", "--socket", "--listen", "--max-connections")
    return out[:1]


def main():
    files = database(sys.argv[1:])
    side = files[0] + ".rowids" if files else None
    tables = json.load(open(side)) if side and os.path.exists(side) else {}
    text = sys.stdin.read()
    if re.search(r"INTEGER\s+PRIMARY\s+KEY[^;]*WITHOUT\s+ROWID", text, re.I):  # (such a table has no rowid: all stays as it is)
        tables["*"] = []
    if "*" not in tables:
        text = rewrite(text, tables)
    p = subprocess.run([BIN, *sys.argv[1:]], input=text, text=True, stdout=subprocess.PIPE)
    sys.stdout.write(p.stdout)
    sys.stdout.flush()
    if side:
        json.dump(tables, open(side, "w"))
    if LOG and not p.returncode:
        lite = sqlite3.connect(files[0] + ".lite" if files else ":memory:", isolation_level=None)
        lite.execute("PRAGMA synchronous = OFF")
        sql, lines = statements(text), p.stdout.splitlines()
        with open(LOG, "a") as log:
            if "--json" in sys.argv and len(sql) == len(lines) and not any(ALONE.search(q) for q in sql):
                compare(sql, lines, lite, log)
            elif files:
                for q in sql:
                    try:
                        lite.execute(q)
                    except (sqlite3.Error, sqlite3.Warning):
                        pass
    sys.exit(p.returncode)


if __name__ == "__main__":
    main()
