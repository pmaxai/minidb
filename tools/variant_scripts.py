#!/usr/bin/env python3
"""The scripts of unittests/sql written other ways (tools/variant_shell.py:
through views that compute, UNION ALL halves, joins, WITH tables, with other
indexes and collations), each answer beside sqlite3's. What differs is to be
read: much of it is on purpose (branches, vectors, names in double quotes,
messages of newer versions, the order of rows that nobody asked for, which --rows leaves out).

    python3 tools/variant_scripts.py [--bin ./minidb] [--kinds exprs,union] [--rows] [FILE.sql …]
"""
import argparse
import glob
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
ALL = "exprs,union,joined,stored,views,with,nocase,items,desc,extra"
OURS = re.compile(r"\bBRANCH\b|\bVECTOR\b|\bPRAGMA\b|\bEXPLAIN\b|minidb_|generate_series|sqlite_version|\bembed\(|\bvector\(|vec_distance", re.I)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--kinds", default=ALL)
    ap.add_argument("--rows", action="store_true")
    ap.add_argument("files", nargs="*")
    a = ap.parse_args()
    files = a.files or sorted(glob.glob(os.path.join(ROOT, "unittests/sql/*.sql")))
    shell = os.path.join(ROOT, "tools/variant_shell.py")
    total = 0
    with tempfile.TemporaryDirectory() as tmp:
        for kind in a.kinds.split(","):
            seen = set()
            for f in files:
                log = os.path.join(tmp, "log")
                open(log, "w").close()
                env = dict(os.environ, MINIDB_VARIANT=kind, MINIDB_VARIANT_BIN=os.path.abspath(a.bin), MINIDB_VARIANT_LOG=log)
                try:
                    subprocess.run([sys.executable, shell, "--json"], stdin=open(f), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, timeout=120)
                except subprocess.TimeoutExpired:
                    print(f"{kind}: {os.path.basename(f)}: no answer within 120 s")
                for line in open(log):
                    d = json.loads(line)
                    if d["q"] in seen or OURS.search(d["q"]) or any(re.match(r"\s*(USE|CREATE) BRANCH|.*generate_series", b, re.I | re.S) for b in d["before"]):
                        continue
                    if (a.rows and d["kind"] == "order") or ("syntax error" in d["sqlite"] and '"ok": false' in d["minidb"]):
                        continue
                    seen.add(d["q"])
                    total += 1
                    print(f"{kind}: {os.path.basename(f)}: {d['kind']}: {d['q'][:400]}\n   minidb {d['minidb'][:200]}\n  sqlite3 {d['sqlite'][:200]}", flush=True)
    print(f"{len(files)} scripts, {total} different answers to read")


if __name__ == "__main__":
    main()
