#!/usr/bin/env python3
"""A stand-in for `minidb --json` that reads every `x.id` as `x.rowid`: the
two names of an INTEGER PRIMARY KEY take different ways through the planner
and have to find the same rows (EXISTS (… = t.rowid) once found none):

    MINIDB_BIN=./minidb tools/probe_exists_in.py --bin tools/rowid_shell.py

A statement that fails in this form (the id of a view, of a subquery) is
answered in its own. For probes whose tables all have id INTEGER PRIMARY KEY.
"""
import json
import os
import re
import subprocess
import sys

BIN = os.environ.get("MINIDB_BIN") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "minidb")


def main():
    sql = sys.stdin.read()
    run = lambda s: subprocess.run([BIN] + sys.argv[1:], input=s, capture_output=True, text=True)
    plain, by_rowid = run(sql), run(re.sub(r"\b([a-zA-Z_]\w*)\.id\b", r"\1.rowid", sql))
    a, b = plain.stdout.splitlines(), by_rowid.stdout.splitlines()
    if by_rowid.returncode or len(a) != len(b):
        sys.stderr.write(by_rowid.stderr)
        print("\n".join(b))
        return by_rowid.returncode or 3
    for x, y in zip(a, b):
        if x != y and x.startswith('{"ok": true, "columns"') and y.startswith('{"ok": true, "columns"'):
            y = json.dumps(dict(json.loads(y), columns=json.loads(x)["columns"]), ensure_ascii=False)
        print(y if y.startswith('{"ok": true') else x)
    return 0


sys.exit(main())
