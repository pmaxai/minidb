#!/usr/bin/env python3
"""Kill tests with large commits (stage 6 durability): batches of 200 to
20000 rows of ~1 KB each, so commits write ~50 to ~5000 pages: listed as
runs in the meta page (one sync, checked at open) up to 4096 pages, two
syncs past that. The program is killed at random moments, also while it
writes the next commit; after each kill every batch whose line was
printed must be there in full, any other complete or absent, and the
database must open; every few rounds a reopen checks the meta page's
runs against the file (pager_open verifies them).

usage: tools/probe_crash_big.py [--bin ./minidb] [--rounds 12] [--seed 1]
"""
import argparse
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time


PAD = "p" * 1000


def query(binp, db, sql):
    r = subprocess.run([binp, "--json", db], input=sql, capture_output=True, text=True, timeout=300)
    return [json.loads(line) for line in r.stdout.splitlines()]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    binp = os.path.abspath(args.bin)
    rng = random.Random(args.seed)
    work = tempfile.mkdtemp(prefix="minidb-crashbig-")
    db = os.path.join(work, "c.db")
    try:
        if any(not r.get("ok") for r in query(binp, db, "CREATE TABLE log (batch INTEGER, i INTEGER, payload TEXT);\n")):
            sys.exit("setup failed")
        nxt, problems, sizes = 1, 0, {}
        for k in range(args.rounds):
            rows = rng.choice([200, 1000, 3000, 20000])
            stmts = []
            for b in range(nxt, nxt + 40):
                sizes[b] = rows
                stmts.append((f"WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < {rows - 1}) "
                              f"INSERT INTO log SELECT {b}, i, '{PAD}' || i FROM n;", b))
                if rng.random() < 0.2:
                    stmts.append((f"DELETE FROM log WHERE batch = {b} AND i % 7 = 3;", -b))
                    sizes[b] = rows - len([i for i in range(rows) if i % 7 == 3])
            p = subprocess.Popen([binp, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=subprocess.DEVNULL)

            def feed():
                try:
                    for sql, _ in stmts:
                        p.stdin.write((sql + "\n").encode())
                    p.stdin.close()
                except (BrokenPipeError, OSError, ValueError):
                    pass

            feeder = threading.Thread(target=feed, daemon=True)
            feeder.start()
            target, done, idx, confirmed = rng.randint(1, 4), 0, 0, {}
            for raw in p.stdout:
                sql, batch = stmts[idx]
                idx += 1
                if not json.loads(raw).get("ok"):
                    sys.exit(f"workload statement failed: {sql[:60]}")
                if batch > 0:
                    confirmed[batch] = rows
                else:
                    confirmed[-batch] = sizes[-batch]
                done += 1
                if done >= target:
                    time.sleep(rng.choice([0, 0.0005, 0.002, 0.01, 0.03]))
                    break
            p.send_signal(signal.SIGKILL)
            p.wait()
            feeder.join()
            res = query(binp, db, "SELECT batch, count(*) FROM log GROUP BY batch;\n")
            if len(res) != 1 or not res[0].get("ok"):
                print("PROBLEM round", k, "reopen failed:", res[:1])
                problems += 1
                break
            present = {b: c for b, c in res[0]["rows"]}
            for b, c in confirmed.items():
                if b >= nxt and present.get(b, 0) < min(c, sizes[b]):
                    print("PROBLEM round", k, "batch", b, "has", present.get(b), "rows, confirmed", c)
                    problems += 1
            for b, c in present.items():
                if b >= nxt and c not in (rows, sizes[b]):
                    print("PROBLEM round", k, "batch", b, "partial:", c, "rows")
                    problems += 1
            nxt = max([nxt] + list(present)) + 1
        print(f"{args.rounds} kill rounds with large commits, {problems} problems")
        return 1 if problems else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
