#!/usr/bin/env python3
"""Disk full: writes on a 1 MB tmpfs until commits fail.

A statement whose commit cannot be written must answer internal_error and
change nothing: later SELECTs (in the same session and after reopening)
see only what was committed, on main and on a branch. Needs permission to
mount a tmpfs (root in the cloud container); otherwise it says skipped.

usage: tools/probe_disk_full.py [--bin ./minidb-check]
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

FILL = "INSERT INTO t(a) SELECT '{pad}' || x FROM (WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<200) SELECT x FROM c);"


def run(binp, db, sql):
    r = subprocess.run([binp, "--json", db], input=sql, capture_output=True, text=True, timeout=300)
    if r.returncode != 0 or "Sanitizer" in r.stderr or "runtime error" in r.stderr:
        sys.exit(f"PROBLEM: exit {r.returncode}: {r.stderr[-500:]}")
    return [json.loads(line) for line in r.stdout.splitlines()]


def scenario(binp, db, on_branch):
    pad = "y" * 100
    sql = ["CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT);", "INSERT INTO t(a) VALUES ('main row');"]
    if on_branch:
        sql += ["CREATE BRANCH b;", "USE BRANCH b;"]
    for _ in range(60):
        sql += [FILL.format(pad=pad), "SELECT count(*) FROM t;"]
    out = run(binp, db, "\n".join(sql) + "\n")
    if len(out) != len(sql):
        sys.exit(f"PROBLEM: {len(out)} lines for {len(sql)} statements")
    committed, failures = None, 0
    for stmt, res in zip(sql, out):
        if stmt.startswith("INSERT INTO t(a) SELECT"):
            if res["ok"]:
                committed = (committed or 1) + 200
            else:
                failures += 1
                if res["error"]["code"] != "internal_error":
                    sys.exit(f"PROBLEM: failed write gave {res['error']}")
        elif stmt.startswith("SELECT count"):
            if not res["ok"] or res["rows"][0][0] != (committed or 1):
                sys.exit(f"PROBLEM: count {res} after {committed} committed rows")
    reopen = run(binp, db, ("USE BRANCH b;\n" if on_branch else "") + "SELECT count(*) FROM t;\n")
    if reopen[-1]["rows"][0][0] != (committed or 1):
        sys.exit(f"PROBLEM: after reopening {reopen[-1]} vs {committed}")
    return committed, failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb-check")
    args = ap.parse_args()
    binp = os.path.abspath(args.bin)
    mnt = tempfile.mkdtemp(prefix="minidb-full-")
    if subprocess.run(["mount", "-t", "tmpfs", "-o", "size=1m", "tmpfs", mnt], capture_output=True).returncode != 0:
        print("skipped: cannot mount a tmpfs here")
        os.rmdir(mnt)
        return 0
    try:
        for on_branch in (False, True):
            for f in os.listdir(mnt):
                os.remove(os.path.join(mnt, f))
            committed, failures = scenario(binp, os.path.join(mnt, "f.db"), on_branch)
            if not failures:
                sys.exit("PROBLEM: the disk never filled up")
            print(f"{'branch' if on_branch else 'main'}: {committed} rows committed, {failures} writes failed "
                  "with internal_error, reads unaffected")
        print("ok")
        return 0
    finally:
        subprocess.run(["umount", mnt], capture_output=True)
        os.rmdir(mnt)


if __name__ == "__main__":
    sys.exit(main())
