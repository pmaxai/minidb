#!/usr/bin/env python3
"""Area worker_wake: the methods apart and early answer what MINIDB_STATEMENTS=serial answers, and leave
every thread the cores the process may use.

For each method (kernel, apart, early), with all cores and with the process bound to one core or to two
(taskset, where there are that many): a table is loaded, then blocks of 2 to 40 SELECTs are sent with
pauses of 0 to 0.3 s between them (the first block right after the load, so a process's first run is
among them). Checked:
1. every answer is the one a serial engine gives for the same statement;
2. after each block, every thread of the engine may use all cores of the process again, or is asleep and
   bound to a single core of the process (a worker that was sent to a core and has had no statement yet);
   after a last block of 300 statements, which gives every worker work (up to 16 cores), no thread is
   bound to a core any more;
3. runs happened at all (the trace), so the method's code was reached.

    python3 tools/probe_worker_wake.py [--bin ./minidb] [--blocks 25] [--seed 1] [--rows 20000]

Exit status 1 if a check fails. With --bin ./minidb-check or ./minidb-threads a report on standard error
fails it too.
"""
import argparse
import json
import os
import random
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def setup(rows):
    return ["CREATE TABLE t (id INTEGER PRIMARY KEY, x INTEGER, y REAL, s TEXT);",
            "INSERT INTO t SELECT value, value * 7919 % 1000, value * 0.37, 'row ' || (value % 97) FROM "
            f"(WITH RECURSIVE c(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM c WHERE value < {rows}) SELECT value FROM c);"]


def select(r):
    k = r.randrange(6)
    if k == 0:
        return f"SELECT count(*), sum(x), min(y) FROM t WHERE x % {r.randrange(2, 40)} = {r.randrange(2)};"
    if k == 1:
        return f"SELECT s, count(*) FROM t WHERE x < {r.randrange(1000)} GROUP BY s ORDER BY 2 DESC, 1 LIMIT {r.randrange(1, 9)};"
    if k == 2:
        return f"SELECT id, x FROM t WHERE y > {r.randrange(7000)} ORDER BY x DESC, id LIMIT {r.randrange(1, 12)};"
    if k == 3:
        return f"SELECT count(DISTINCT x) FROM t WHERE id BETWEEN {r.randrange(9000)} AND {r.randrange(9000, 20000)};"
    if k == 4:
        return f"SELECT {r.randrange(1000)}, 'quick';"
    return f"SELECT avg(y), max(s) FROM t WHERE s = 'row {r.randrange(97)}';"


class Engine:
    def __init__(self, binary, env, cores):
        cmd = [binary, "--json"]
        if cores:
            cmd = ["taskset", "-c", cores] + cmd
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  env=dict(os.environ, **env), bufsize=0)

    def run(self, statements):
        os.write(self.p.stdin.fileno(), "".join(s + "\n" for s in statements).encode())
        data = b""
        while data.count(b"\n") < len(statements):
            more = os.read(self.p.stdout.fileno(), 1 << 20)
            if not more:
                raise RuntimeError("the engine stopped")
            data += more
        return data.decode().split("\n")[:len(statements)]

    def threads(self):
        """(allowed cores, state) of every thread."""
        out = []
        base = f"/proc/{self.p.pid}/task"
        for t in os.listdir(base):
            try:
                text = open(f"{base}/{t}/status").read()
            except OSError:
                continue
            out.append((re.search(r"Cpus_allowed_list:\s*(\S+)", text).group(1), re.search(r"State:\s*(\S)", text).group(1)))
        return out

    def close(self):
        self.p.stdin.close()
        err = self.p.stderr.read().decode()
        self.p.wait()
        return err


def cores_of(text):
    out = set()
    for part in text.split(","):
        a, _, b = part.partition("-")
        out.update(range(int(a), int(b or a) + 1))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--blocks", type=int, default=25)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rows", type=int, default=20000)
    args = ap.parse_args()
    mine = sorted(os.sched_getaffinity(0))
    bindings = [None]
    if shutil.which("taskset"):
        bindings += [str(mine[0])] + ([str(mine[-1])] if len(mine) > 1 else []) + ([f"{mine[0]},{mine[1]}"] if len(mine) > 2 else [])
    bad = 0
    for method in ("kernel", "apart", "early"):
        for cores in bindings:
            r = random.Random(args.seed * 1000 + len(cores or ""))
            allowed = set(mine) if cores is None else cores_of(cores)
            serial = Engine(args.bin, {"MINIDB_STATEMENTS": "serial"}, None)
            e = Engine(args.bin, {"MINIDB_WORKER_WAKE": method, "MINIDB_STATEMENTS_TRACE": "1"}, cores)
            serial.run(setup(args.rows))
            e.run(setup(args.rows))
            differ = masks = n = 0
            for b in range(args.blocks):
                if b:
                    time.sleep(r.choice((0, 0, 0.002, 0.05, 0.3)))
                block = [select(r) for _ in range(r.randrange(2, 41))]
                want, got = serial.run(block), e.run(block)
                n += len(block)
                for s, w, g in zip(block, want, got):
                    if w != g:
                        differ += 1
                        if differ <= 3:
                            print(f"worker_wake={method}, cores {cores or 'all'}: differs from serial: {s}\n  serial: {w[:200]}\n  got:    {g[:200]}")
                for listed, state in e.threads():
                    have = cores_of(listed)
                    if have != allowed and not (len(have) == 1 and have <= allowed and state == "S"):
                        masks += 1
                        if masks <= 3:
                            print(f"worker_wake={method}, cores {cores or 'all'}: a thread (state {state}) may use cores {listed}, the process {sorted(allowed)}")
            last = [select(r) for _ in range(300)]
            if serial.run(last) != e.run(last):
                differ += 1
                print(f"worker_wake={method}, cores {cores or 'all'}: the last block differs from serial")
            n += len(last)
            for listed, state in e.threads():
                if cores_of(listed) != allowed and len(mine) <= 16:
                    masks += 1
                    print(f"worker_wake={method}, cores {cores or 'all'}: after the last block a thread (state {state}) may use cores {listed}, the process {sorted(allowed)}")
            serial.close()
            err = e.close()
            m = re.search(r"statements parallel: (\d+) runs, (\d+) statements in them", err)
            runs = int(m.group(1)) if m else 0
            rest = [ln for ln in err.split("\n") if ln and not ln.startswith("minidb: statements ")]
            wants_runs = len(allowed) > 1 and len(mine) > 1
            ok = not differ and not masks and not rest and (runs > 0 or not wants_runs) and e.p.returncode == 0
            bad += not ok
            print(f"worker_wake={method:6s} cores {cores or 'all':5s}: {n} statements in {args.blocks + 1} blocks, {differ} differ from serial, "
                  f"{masks} threads with other cores, {runs} runs" + ("" if ok else "   FAILED") + (("\n  " + "\n  ".join(rest[:5])) if rest else ""))
    print("probe_worker_wake:", "ok" if not bad else f"{bad} FAILED")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
