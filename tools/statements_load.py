#!/usr/bin/env python3
"""Area statements: the load of tests/bench.py's load_rows (BEGIN, INSERTs of 1000 literal rows each, COMMIT,
written in one piece to a program with a database file) with two methods in turn, N times each. Prints the
medians and best times of the whole load, of the part before the COMMIT's answer and of the COMMIT, and
what the method ahead reports (MINIDB_STATEMENTS_TRACE).

    python3 tools/statements_load.py [-n 7] [--rows 1000000] [--modes parallel,ahead] [--memory] [--bin ./minidb]"""
import argparse, os, re, shutil, statistics, subprocess, sys, tempfile, threading, time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=7)
    ap.add_argument("--rows", type=int, default=1_000_000)
    ap.add_argument("--modes", default="parallel,ahead")
    ap.add_argument("--memory", action="store_true", help="no database file")
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    args = ap.parse_args()
    modes = args.modes.split(",")
    rows = [(i, i % 1000, (i * 7919 % 10007) / 7.0, f"n{i * 31 % 99991}") for i in range(1, args.rows + 1)]
    stmts = ["BEGIN;"]
    for start in range(0, len(rows), 1000):
        stmts.append("INSERT INTO big VALUES " + ", ".join(f"({a}, {b}, {c!r}, '{d}')" for a, b, c, d in rows[start:start + 1000]) + ";")
    stmts.append("COMMIT;")
    payload = "".join(s + "\n" for s in stmts).encode()
    want = f"[[{args.rows}, {sum(r[1] for r in rows)}]]"
    del rows
    times, traces = {m: [] for m in modes}, {}
    for i in range(args.n):
        for mode in modes if i % 2 == 0 else modes[::-1]:
            d = tempfile.mkdtemp()
            try:
                with open(os.path.join(d, "err"), "w+b") as errf:
                    p = subprocess.Popen([args.bin, "--json"] + ([] if args.memory else [os.path.join(d, "sql.db")]),
                                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errf,
                                         env=dict(os.environ, MINIDB_STATEMENTS=mode, MINIDB_STATEMENTS_TRACE="1"))
                    p.stdin.write(b"CREATE TABLE big (id INTEGER PRIMARY KEY, grp INTEGER, val REAL, name TEXT);\n")
                    p.stdin.flush()
                    p.stdout.readline()

                    def write():
                        p.stdin.write(payload)
                        p.stdin.flush()

                    t0 = time.perf_counter()
                    w = threading.Thread(target=write, daemon=True)
                    w.start()
                    before = 0.0
                    for k in range(len(stmts)):
                        line = p.stdout.readline()
                        if b'"ok": true' not in line:
                            sys.exit(f"{mode}: statement {k + 1}: {line[:300]!r}")
                        if k == len(stmts) - 2:
                            before = time.perf_counter() - t0
                    whole = time.perf_counter() - t0
                    w.join()
                    p.stdin.write(b"SELECT count(*), sum(grp) FROM big;\n")
                    p.stdin.close()
                    check = p.stdout.readline().decode()
                    p.wait()
                    if want not in check:
                        sys.exit(f"{mode}: wrong rows: {check[:300]}")
                    errf.seek(0)
                    m = re.search(r"statements ahead: (.*)", errf.read().decode("utf-8", "replace"))
                    if m:
                        traces[mode] = m.group(1)
                times[mode].append((whole, before, whole - before))
            finally:
                shutil.rmtree(d, ignore_errors=True)
    base = None
    for mode in modes:
        v = times[mode]
        med = [statistics.median(x[k] for x in v) for k in range(3)]
        best = [min(x[k] for x in v) for k in range(3)]
        base = base or med[0]
        print(f"{mode:9} load {med[0]:.4f} s (best {best[0]:.4f})  before COMMIT {med[1]:.4f} (best {best[1]:.4f})  "
              f"COMMIT {med[2]:.4f} (best {best[2]:.4f})  x{base / med[0]:.2f}")
    for mode, t in traces.items():
        print(f"  {mode}, last run: {t}")


if __name__ == "__main__":
    main()
