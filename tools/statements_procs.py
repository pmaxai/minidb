#!/usr/bin/env python3
"""Area statements: a statement must see every commit of another process that was finished
before the statement was sent, also in the middle of a run of waiting SELECTs. One program
(MINIDB_STATEMENTS=parallel, MINIDB_STATEMENTS_MIN_US=0) is fed a steady stream of numbered
SELECTs that count the rows of a table; meanwhile a second program inserts one row at a time.
Every SELECT written after an INSERT's answer came back must count that row.

    python3 tools/statements_procs.py [--rounds 30] [--bin ./minidb] [--mode parallel]"""
import argparse, json, os, subprocess, sys, tempfile, threading, time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=30)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--mode", default="parallel")
    args = ap.parse_args()
    env = dict(os.environ, MINIDB_STATEMENTS=args.mode, MINIDB_STATEMENTS_MIN_US="0", MINIDB_STATEMENTS_TRACE="1",
               MINIDB_BUSY_TIMEOUT="5000")
    with tempfile.TemporaryDirectory() as d:
        db = os.path.join(d, "p.db")
        setup = ("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER);\n"
                 "WITH RECURSIVE g(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM g WHERE x < 100000) "
                 "INSERT INTO t SELECT x, x % 7 FROM g;\n")
        err = open(os.path.join(d, "err.txt"), "wb")
        a = subprocess.Popen([args.bin, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err, env=env)
        # (the program that made the table has its rows in memory: only then are there runs)
        a.stdin.write(setup.encode())
        a.stdin.flush()
        for _ in range(2):
            assert json.loads(a.stdout.readline())["ok"]
        lock = threading.Lock()
        state = {"sent": 0, "stop": False}

        def feed():
            i = 0
            while not state["stop"]:
                chunk = "".join(f"SELECT {i + k}, count(*) FROM t WHERE a + 0 >= 0;\n" for k in range(8))
                a.stdin.write(chunk.encode())
                a.stdin.flush()
                i += 8
                with lock:
                    state["sent"] = i
            a.stdin.close()

        got = {}

        def read():
            for raw in a.stdout:
                r = json.loads(raw)
                got[r["rows"][0][0]] = r["rows"][0][1]

        tf = threading.Thread(target=feed)
        tr = threading.Thread(target=read)
        tf.start(), tr.start()
        marks = []  # (first statement written after the commit was answered, rows then)
        rows = 100000
        for _ in range(args.rounds):
            time.sleep(0.02)
            p = subprocess.run([args.bin, "--json", db], input=b"INSERT INTO t (a) VALUES (1);\n", capture_output=True, env=env)
            ok = json.loads(p.stdout.split(b"\n")[0]).get("ok")
            if not ok:
                print("the INSERT failed:", p.stdout[:300])
                continue
            rows += 1
            with lock:
                marks.append((state["sent"] + 8, rows))  # (+8: a chunk may be on its way)
        time.sleep(0.05)
        state["stop"] = True
        tf.join(), tr.join()
        a.wait()
        err.close()
        trace = open(os.path.join(d, "err.txt")).read().strip()
    bad = 0
    for first, need in marks:
        for i in range(first, max(got) + 1):
            if i in got and got[i] < need:
                bad += 1
                print(f"statement {i} was written after the commit that made {need} rows, but counts {got[i]}")
                break
    order_ok = list(got) == sorted(got)
    print(f"{len(got)} SELECTs answered, {len(marks)} commits by the other program ({len(set(got.values()))} "
          f"different counts seen), {bad} stale answers, answers in order: {order_ok}; {trace}")
    sys.exit(1 if bad or not order_ok or not marks else 0)


if __name__ == "__main__":
    main()
