#!/usr/bin/env python3
"""The statements of a file in minidb and in SQLite (Python's sqlite3, allowed
for tools by SPEC hard rule 2): what differs in the rows, their order, the
names of the columns, or whether it is an error.

  tools/compare.py FILE.sql [--bin ./minidb] [--messages]

--messages: the errors' texts, too.
"""
import argparse
import json
import math
import os
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def split(text):
    out, cur = [], ""
    for line in text.splitlines(True):
        if not cur.strip() and line.startswith("--"):
            continue
        cur += line
        if sqlite3.complete_statement(cur):
            out.append(cur.strip())
            cur = ""
    return out


def as_json(v):
    if isinstance(v, bytes):
        return {"blob": v.hex()}
    if isinstance(v, float) and (math.isinf(v) or math.isnan(v)):
        return repr(v)
    return v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--messages", action="store_true")
    a = ap.parse_args()
    statements = split(open(a.file).read())
    run = subprocess.run([a.bin, "--json"], input="\n".join(statements) + "\n", text=True, capture_output=True)
    answers = run.stdout.splitlines()
    if len(answers) != len(statements):
        print(f"{len(answers)} answers for {len(statements)} statements\n{run.stderr[-500:]}")
    db = sqlite3.connect(":memory:", isolation_level=None)
    differ = 0
    for q, line in zip(statements, answers):
        got = json.loads(line)
        names = None
        try:
            c = db.execute(q)
            want = [[as_json(v) for v in row] for row in c.fetchall()]
            names = [x[0] for x in c.description] if c.description else None
        except sqlite3.Error as e:
            want = str(e)
        if isinstance(want, str):
            same = not got["ok"] and (not a.messages or got["error"]["message"] == want)
        else:
            same = got["ok"] and json.dumps(got.get("rows", [])) == json.dumps(want) and (names is None or got.get("columns") == names)
        if not same:
            differ += 1
            print(f"{q[:400]}\n  minidb {line[:400]}\n  sqlite {names} {str(want)[:400]}")
    print(f"{len(statements)} statements, {differ} differ")
    return differ > 0


if __name__ == "__main__":
    sys.exit(main())
