#!/usr/bin/env python3
"""Kill tests on a branch (SPEC stage 10: the stage 6 durability rules
apply to every branch). Like tests/run.py's .crash files, but the
batches go to branch b (started with --branch b, or USE BRANCH b), the
program is killed at random moments, and after each kill: every batch
whose line was printed is on b in full, any other is complete or absent,
the transaction counter matches, and main never changes.

usage: tools/probe_crash_branch.py [--bin ./minidb] [--rounds 12] [--seed 1]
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


def query(binp, db, sql):
    r = subprocess.run([binp, "--json", db], input=sql, capture_output=True, text=True, timeout=120)
    return [json.loads(line) for line in r.stdout.splitlines()]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    binp = os.path.abspath(args.bin)
    rng = random.Random(args.seed)
    work = tempfile.mkdtemp(prefix="minidb-crashbr-")
    db = os.path.join(work, "c.db")
    try:
        setup = ("CREATE TABLE log (batch INTEGER, i INTEGER, payload TEXT);\nCREATE TABLE counter (n INTEGER);\n"
                 "INSERT INTO counter VALUES (0);\nINSERT INTO log VALUES (0, 0, 'main only');\nCREATE BRANCH b;\n")
        if any(not r.get("ok") for r in query(binp, db, setup)):
            sys.exit("setup failed")
        confirmed, nxt, problems = set(), 1, 0
        txn_set = set()  # batches written inside transactions (they count in counter)
        for k in range(args.rounds):
            rows = rng.choice([1, 5, 50, 300])
            txn = rng.random() < 0.5
            via_use = rng.random() < 0.5
            stmts = [("USE BRANCH b;", None)] if via_use else []
            for b in range(nxt, nxt + 300):
                values = ", ".join(f"({b}, {i}, 'p{b}-{i}')" for i in range(rows))
                if txn:
                    stmts += [("BEGIN;", None), (f"INSERT INTO log VALUES {values};", None),
                              ("UPDATE counter SET n = n + 1;", None), ("COMMIT;", b)]
                else:
                    stmts.append((f"INSERT INTO log VALUES {values};", b))
            argv = [binp, "--json"] + ([] if via_use else ["--branch", "b"]) + [db]
            p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)

            def feed():
                try:
                    for sql, _ in stmts:
                        p.stdin.write((sql + "\n").encode())
                    p.stdin.close()
                except (BrokenPipeError, OSError, ValueError):
                    pass

            feeder = threading.Thread(target=feed, daemon=True)
            feeder.start()
            target, done, idx = rng.randint(1, 15), 0, 0
            for raw in p.stdout:
                sql, batch = stmts[idx]
                idx += 1
                if not json.loads(raw).get("ok"):
                    sys.exit(f"workload statement failed: {sql[:60]}")
                if batch is not None:
                    confirmed.add(batch)
                    done += 1
                    if done >= target:
                        time.sleep(rng.choice([0, 0, 0.0005, 0.002]))
                        break
            p.send_signal(signal.SIGKILL)
            p.wait()
            feeder.join()
            try:
                p.stdin.close()
            except (BrokenPipeError, OSError, ValueError):
                pass
            res = query(binp, db, "USE BRANCH b;\nSELECT batch, count(*) FROM log GROUP BY batch;\nSELECT n FROM counter;\n"
                        "USE BRANCH main;\nSELECT count(*), max(batch) FROM log;\nSELECT n FROM counter;\n")
            if len(res) != 6 or not all(r.get("ok") for r in res):
                print("PROBLEM round", k, "reopen failed:", res[:2])
                problems += 1
                break
            present = {b: c for b, c in res[1]["rows"]}
            missing = sorted(b for b in confirmed if present.get(b) != rows and b >= nxt) + \
                sorted(b for b in confirmed if b not in present)
            partial = [b for b, c in present.items() if b >= nxt and c != rows]
            if missing or partial:
                print("PROBLEM round", k, "missing", missing[:5], "partial", partial[:5])
                problems += 1
            if txn:
                txn_set.update(b for b in present if b >= nxt)
            if res[2]["rows"][0][0] != len([b for b in present if b in txn_set]):
                print("PROBLEM round", k, "counter", res[2]["rows"], "vs", len([b for b in present if b in txn_set]))
                problems += 1
            if res[4]["rows"][0] != [1, 0] or res[5]["rows"][0][0] != 0:
                print("PROBLEM round", k, "main changed:", res[4:])
                problems += 1
            nxt = max([nxt] + list(present)) + 1
            confirmed = {b for b in present if b > 0}
        print(f"{args.rounds} kill rounds on a branch, {problems} problems")
        return 1 if problems else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
