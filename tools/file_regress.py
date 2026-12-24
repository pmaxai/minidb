#!/usr/bin/env python3
"""SQL regression tests on a database file: each unittests/file/NAME.sql is cut
at its lines "-- process…", and each part goes to a process of its own on the
same new file, which finds the tables as the one before left them. What
`BIN --json FILE` prints must equal unittests/file/NAME.expected (checked
against sqlite3 when written; --write writes them).

usage: tools/file_regress.py [--bin ./minidb-check] [--write] [NAME …]
"""
import argparse
import glob
import os
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def output(binary, sql):
    parts = [[]]
    for line in sql.splitlines(keepends=True):
        if line.startswith("-- process"):
            parts.append([])
        else:
            parts[-1].append(line)
    out = []
    with tempfile.TemporaryDirectory() as tmp:
        for n, part in enumerate(parts, 1):
            p = subprocess.run([binary, "--json", os.path.join(tmp, "x.db")], input="".join(part), capture_output=True, text=True)
            out.append(p.stdout)
            if p.returncode or "runtime error" in p.stderr:
                return "".join(out), f"process {n}: exit {p.returncode}\n{p.stderr[-2000:]}"
    return "".join(out), None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("names", nargs="*")
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb-check"))
    ap.add_argument("--write", action="store_true")
    a = ap.parse_args()
    bad = 0
    for path in sorted(glob.glob(os.path.join(ROOT, "unittests", "file", "*.sql"))):
        name = os.path.basename(path)[:-4]
        if a.names and name not in a.names:
            continue
        with open(path) as f:
            out, error = output(os.path.abspath(a.bin), f.read())
        expected = path[:-4] + ".expected"
        if a.write and not error:
            with open(expected, "w") as f:
                f.write(out)
        with open(expected) as f:
            ok = not error and f.read() == out
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} unittests/file/{name}.sql" + (f" {error}" if error else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
