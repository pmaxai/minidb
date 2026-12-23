#!/usr/bin/env python3
"""Area row_write: the load of tests/bench.py's load_rows (BEGIN, INSERTs of 1000 literal rows each, COMMIT,
written in one piece to a program with a database file) with the methods values and cells in turn, N
times each. Prints the medians and best times of the whole load, of the part before the COMMIT's answer
and of the COMMIT, and whether the two database files are the same byte for byte.

    python3 tools/row_write_load.py [-n 7] [--rows 1000000] [--bin ./minidb]"""
import argparse, filecmp, os, shutil, statistics, subprocess, sys, tempfile, threading, time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=7)
    ap.add_argument("--rows", type=int, default=1_000_000)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    args = ap.parse_args()
    modes = ["values", "cells"]
    rows = [(i, i % 1000, (i * 7919 % 10007) / 7.0, f"n{i * 31 % 99991}") for i in range(1, args.rows + 1)]
    stmts = ["BEGIN;"]
    for start in range(0, len(rows), 1000):
        stmts.append("INSERT INTO big VALUES " + ", ".join(f"({a}, {b}, {c!r}, '{d}')" for a, b, c, d in rows[start:start + 1000]) + ";")
    stmts.append("COMMIT;")
    payload = "".join(s + "\n" for s in stmts).encode()
    del rows
    times = {m: [] for m in modes}
    top = tempfile.mkdtemp()
    same = True
    try:
        for i in range(args.n):
            for mode in modes if i % 2 == 0 else modes[::-1]:
                db = os.path.join(top, f"{mode}.db")
                for f in os.listdir(top):
                    if f.startswith(mode + "."):
                        os.remove(os.path.join(top, f))
                p = subprocess.Popen([args.bin, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, env=dict(os.environ, MINIDB_ROW_WRITE=mode))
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
                p.stdin.close()
                p.wait()
                times[mode].append((whole, before, whole - before))
            same = same and filecmp.cmp(os.path.join(top, "values.db"), os.path.join(top, "cells.db"), shallow=False)
    finally:
        shutil.rmtree(top, ignore_errors=True)
    base = None
    for mode in modes:
        v = times[mode]
        med = [statistics.median(x[k] for x in v) for k in range(3)]
        best = [min(x[k] for x in v) for k in range(3)]
        base = base or med
        print(f"{mode:7} load {med[0]:.4f} s (best {best[0]:.4f})  before COMMIT {med[1]:.4f} (best {best[1]:.4f})  "
              f"COMMIT {med[2]:.4f} (best {best[2]:.4f})  load x{base[0] / med[0]:.2f}, COMMIT x{base[2] / med[2]:.2f}")
    print("the files are the same byte for byte" if same else "THE FILES DIFFER")
    sys.exit(0 if same else 1)


if __name__ == "__main__":
    main()
