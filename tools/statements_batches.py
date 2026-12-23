#!/usr/bin/env python3
"""Area statements, method batched: answers that wait to be written
together must never be left behind. Four checks against ./minidb --json
with MINIDB_STATEMENTS=batched (and MINIDB_STATEMENTS_MIN_US=0, so that
every pair of waiting SELECTs starts a run):

1. A client that waits for all its answers before it sends more: random
   bursts of 1 to 40 SELECTs; every burst must be answered whole within
   --limit seconds (a held answer would never come: the client sends
   nothing while it waits).
2. Quick statements with slow ones behind them at the end of a burst: the
   quick answers must arrive long before the slow ones are done.
3. A long burst of quick statements must be handed over in batches (the
   trace's count of writes), and the answers must be those of serial.
4. A client that does not read for a while: nothing is lost, and the
   answers are those of serial.

    python3 tools/statements_batches.py [--bin ./minidb] [--bursts 300] [--limit 5]

Exit status 1 if a check fails. --bin ./minidb-check or ./minidb-threads:
a report on standard error fails it too.
"""
import argparse
import json
import os
import queue
import random
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SETUP = ["CREATE TABLE t (id INTEGER PRIMARY KEY, x INTEGER, s TEXT);",
         "INSERT INTO t SELECT value, value * 7919 % 1000, 'row ' || value FROM "
         "(WITH RECURSIVE c(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM c WHERE value < 3000) SELECT value FROM c);"]


def quick(i):
    return f"SELECT {i}, count(*), sum(x) FROM t WHERE x % 13 = {i % 13};"


def slow(n):
    return f"WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM c WHERE n < {n}) SELECT count(*) FROM c;"


class Client:
    def __init__(self, binary, method, more=None):
        env = dict(os.environ, MINIDB_STATEMENTS=method, MINIDB_STATEMENTS_MIN_US="0", MINIDB_STATEMENTS_TRACE="1")
        env.update(more or {})
        self.p = subprocess.Popen([binary, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, env=env)
        self.q = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for raw in self.p.stdout:
            self.q.put((time.perf_counter(), raw))
        self.q.put(None)

    def send(self, stmts):
        self.p.stdin.write("".join(s + "\n" for s in stmts).encode())
        self.p.stdin.flush()

    def answers(self, n, limit):
        """n answers as (arrival time, parsed line); None if they do not all come in time."""
        got = []
        end = time.perf_counter() + limit
        while len(got) < n:
            try:
                item = self.q.get(timeout=max(0.0, end - time.perf_counter()))
            except queue.Empty:
                return None
            if item is None:
                return None
            got.append((item[0], json.loads(item[1])))
        return got

    def close(self):
        """Ends the program; returns what it wrote to standard error."""
        self.p.stdin.close()
        err = self.p.stderr.read().decode("utf-8", "replace")
        self.p.wait(timeout=60)
        return err


def reports(err):
    return [ln for ln in err.split("\n") if ln and not ln.startswith("minidb: statements ")]


def check_bursts(a, fail):
    r = random.Random(1)
    c = Client(a.bin, "batched")
    c.send(SETUP)
    if c.answers(len(SETUP), 60) is None:
        return fail("setup got no answer")
    for b in range(a.bursts):
        k = r.randint(1, 40)
        stmts = [quick(b * 100 + i) for i in range(k)]
        c.send(stmts)
        got = c.answers(k, a.limit)
        if got is None:
            fail(f"burst {b}: {k} statements sent, not all answered within {a.limit} s")
            break
        for i, (_, ans) in enumerate(got):
            if not ans.get("ok") or ans["rows"][0][0] != b * 100 + i:
                fail(f"burst {b}: answer {i} is {str(ans)[:120]}")
                break
    err = c.close()
    if reports(err):
        fail("standard error: " + "; ".join(reports(err))[:400])
    print(f"1. {a.bursts} bursts, each answered whole before the next was sent")


def check_slow_last(a, fail):
    c = Client(a.bin, "batched")
    c.send(SETUP)
    c.answers(len(SETUP), 60)
    n = 200000  # a slow statement of about half a second
    while True:
        t0 = time.perf_counter()
        c.send([slow(n)])
        if c.answers(1, 120) is None:
            return fail("the slow statement got no answer")
        took = time.perf_counter() - t0
        if took >= 0.4 or n > 100000000:
            break
        n = int(n * max(2.0, 0.6 / max(took, 1e-3)))
    worst = 0.0
    for rnd in range(5):
        stmts = [quick(i) for i in range(5)] + [slow(n), slow(n)]
        t0 = time.perf_counter()
        c.send(stmts)
        got = c.answers(len(stmts), 120)
        if got is None:
            return fail("quick statements before slow ones: not all answered")
        quick_at, all_at = got[4][0] - t0, got[-1][0] - t0
        worst = max(worst, quick_at / all_at)
        if quick_at > all_at / 4:
            fail(f"round {rnd}: the 5 quick answers came after {quick_at * 1e3:.1f} ms, "
                 f"the slow statements behind them were done after {all_at * 1e3:.1f} ms")
    c.close()
    print(f"2. quick answers before slow statements: at most {worst * 100:.1f}% of the burst's time")


def serial_lines(a, stmts):
    env = dict(os.environ, MINIDB_STATEMENTS="serial")
    p = subprocess.run([a.bin, "--json"], input="".join(s + "\n" for s in SETUP + stmts).encode(), capture_output=True,
                       env=env, timeout=600)
    return p.stdout.decode().strip().split("\n")[len(SETUP):]


def check_batches(a, fail):
    stmts = [quick(i) for i in range(4000)]
    want = serial_lines(a, stmts)
    env = dict(os.environ, MINIDB_STATEMENTS="batched", MINIDB_STATEMENTS_MIN_US="0", MINIDB_STATEMENTS_TRACE="1")
    p = subprocess.run([a.bin, "--json"], input="".join(s + "\n" for s in SETUP + stmts).encode(), capture_output=True,
                       env=env, timeout=600)
    got = p.stdout.decode().strip().split("\n")[len(SETUP):]
    err = p.stderr.decode("utf-8", "replace")
    if got != want:
        fail(f"4000 quick statements: the answers differ from serial's ({len(got)} lines, {len(want)})")
    if reports(err):
        fail("standard error: " + "; ".join(reports(err))[:400])
    sent = writes = 0
    for ln in err.split("\n"):
        if "statements batched:" in ln:
            words = ln.split()
            sent, writes = int(words[3]), int(words[-2])
    if sent < 3000 or writes * 4 > sent:
        fail(f"4000 quick statements: {sent} answers of runs in {writes} writes: not in batches")
    print(f"3. 4000 quick statements: {sent} answers of runs handed over in {writes} writes, as serial's")


def check_slow_reader(a, fail):
    stmts = [f"SELECT {i}, s, x FROM t WHERE id > {i % 50} LIMIT 400;" for i in range(3000)]  # ~8 KB an answer
    want = serial_lines(a, stmts)
    c = Client.__new__(Client)
    env = dict(os.environ, MINIDB_STATEMENTS="batched", MINIDB_STATEMENTS_MIN_US="0", MINIDB_STATEMENTS_TRACE="1")
    c.p = subprocess.Popen([a.bin, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    writer = threading.Thread(target=lambda: (c.send(SETUP + stmts), c.p.stdin.close()), daemon=True)
    writer.start()
    time.sleep(1.0)  # (the program fills the pipe and has to wait for this reader)
    out = c.p.stdout.read().decode().strip().split("\n")[len(SETUP):]
    err = c.p.stderr.read().decode("utf-8", "replace")
    c.p.wait(timeout=60)
    writer.join(timeout=5)
    if out != want:
        fail(f"a client that reads late: the answers differ from serial's ({len(out)} lines, {len(want)})")
    if reports(err):
        fail("standard error: " + "; ".join(reports(err))[:400])
    print(f"4. a client that reads a second late: {len(out)} answers ({sum(map(len, out)) >> 20} MB), as serial's")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--bursts", type=int, default=300)
    ap.add_argument("--limit", type=float, default=5.0)
    a = ap.parse_args()
    bad = []

    def fail(msg):
        bad.append(msg)
        print("FAIL: " + msg)
    check_bursts(a, fail)
    check_slow_last(a, fail)
    check_batches(a, fail)
    check_slow_reader(a, fail)
    print("statements_batches: " + ("ok" if not bad else f"{len(bad)} failed"))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
