#!/usr/bin/env python3
"""Group commits that fail: a server whose database is on a small tmpfs,
with clients that insert at full speed (one request at a time, several at
once, and one that does not read its answers for a while) until the disk is
full; later a ballast file is removed and writing works again.

Every answer must come, in order; an insert is in the file at the end if
and only if its answer was ok; a failed one answers internal_error with
the statement's position; reads work all the time; the server ends with
code 0. Needs to mount a tmpfs (root); otherwise it says skipped.

  tools/probe_server_full.py [--bin ./minidb-check] [--rounds N] [--seed S]
"""
import argparse
import json
import os
import random
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
problems = []


def client(sock, cid, kind, until, seed, done):
    rng = random.Random(seed * 100 + cid)
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock)
    f = s.makefile("rb")
    s.sendall(b'{"prepare": "ins", "sql": "  INSERT INTO t VALUES (?, ?)"}\n')
    f.readline()
    i, failed = 0, 0
    while time.time() < until:
        n = 1 if kind == "one" else rng.randint(2, 40) if kind == "many" else 6000
        ids = [cid * 10_000_000 + i + k for k in range(n)]
        i += n
        out = []
        for x in ids:
            out.append('{"run": "ins", "params": [%d, "%s"]}\n' % (x, "x" * rng.choice([5, 50, 400])))
            if rng.random() < 0.05:
                out.append('{"sql": "SELECT count(*) FROM t WHERE id = %d"}\n' % x)
        data = "".join(out).encode()
        if kind == "late":  # sends everything, reads nothing until then
            t = threading.Thread(target=s.sendall, args=(data,))
            t.start()
            time.sleep(1)
        else:
            s.sendall(data)
        ok = None
        for line in out:
            res = json.loads(f.readline() or b'{"ok": null}')
            if line.startswith('{"sql"'):
                if res.get("rows") != [[1 if ok else 0]]:
                    problems.append("client %d: after an insert answered ok=%s the row count is %s" % (cid, ok, res))
                continue
            x = json.loads(line)["params"][0]
            ok = res["ok"]
            if ok:
                done.add(x)
            else:
                failed += 1
                e = res["error"]
                if e["code"] != "internal_error" or (e["line"], e["column"]) != (1, 3):
                    problems.append("client %d: %s" % (cid, res))
        if kind == "late":
            t.join()
    s.close()
    return failed


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb-check"))
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    for r in range(args.rounds):
        mnt = tempfile.mkdtemp(prefix="minidb-full-")
        if subprocess.run(["mount", "-t", "tmpfs", "-o", "size=6m", "tmpfs", mnt], capture_output=True).returncode != 0:
            print("skipped: cannot mount a tmpfs here")
            return
        try:
            db, sock, ballast = os.path.join(mnt, "s.db"), os.path.join(tempfile.gettempdir(), "full-%d.sock" % os.getpid()), os.path.join(mnt, "ballast")
            subprocess.run([args.bin, "--json", db], input=b"CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);", stdout=subprocess.DEVNULL, check=True)
            with open(ballast, "wb") as f:
                f.write(b"b" * (4 << 20))
            p = subprocess.Popen([args.bin, "serve", db, "--socket", sock], stdout=subprocess.PIPE)
            p.stdout.readline()
            until = time.time() + 5
            kinds = ["one", "one", "one", "one", "many", "many", "late", "one"]
            sets, fails, threads = [set() for _ in kinds], [0] * len(kinds), []

            def work(k):
                try:
                    fails[k] = client(sock, k + 1, kinds[k], until, args.seed + r, sets[k])
                except Exception as e:  # noqa: BLE001
                    problems.append("client %d: %r" % (k + 1, e))

            for k in range(len(kinds)):
                threads.append(threading.Thread(target=work, args=(k,)))
                threads[-1].start()
            time.sleep(3)
            os.unlink(ballast)
            for t in threads:
                t.join()
            p.send_signal(signal.SIGTERM)
            if p.wait() != 0:
                problems.append("the server ended with %d" % p.returncode)
            out = subprocess.run([args.bin, "--json", db], input=b"SELECT id FROM t; PRAGMA integrity_check;", capture_output=True).stdout.splitlines()
            have = {x[0] for x in json.loads(out[0])["rows"]}
            want = set().union(*sets)
            if have != want:
                problems.append("round %d: %d rows confirmed but missing, %d there but not confirmed" % (r, len(want - have), len(have - want)))
            if json.loads(out[1])["rows"] != [["ok"]]:
                problems.append("integrity_check: %s" % out[1][:200])
            print("round %d: %d inserts confirmed, %d failed" % (r, len(want), sum(fails)))
        finally:
            subprocess.run(["umount", mnt])
            os.rmdir(mnt)
    for x in problems[:20]:
        print(x)
    print("%d problems" % len(problems))
    sys.exit(1 if problems else 0)


main()
