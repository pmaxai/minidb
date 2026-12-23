#!/usr/bin/env python3
"""Area row_write: the methods values and cells must write the same database file, byte for byte.
Every test file (its statements as one script) and every script in unittests/sql runs on a database
file with MINIDB_ROW_WRITE=values, then =cells, in the same folder under the same name (the first
file is moved aside), then with values once more, and with --loads N also N random loads: tables of some columns, rows from a
few bytes to some pages long (chains), in statements of 1 to 20000 rows, updates and deletes, in
and outside transactions, so that batches of several megabytes and several threads meet. The
answers and the files must be equal. A script whose file differs between the two runs of values
(random(), the time) is named and left out. All runs with MINIDB_COMMITS=single and
MINIDB_STATEMENTS=serial: grouped commits depend on the clock.

    python3 tools/row_write_same.py [--bin ./minidb] [--loads 6] [--seed 1] [--threads N] [files...]"""
import argparse, filecmp, glob, os, random, shutil, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from statements_diff import statements  # noqa: E402


EXTRA = {}  # (set from --env)


def load(seed):
    r = random.Random(seed)
    out = []
    ntab = r.choice([1, 2, 3])
    for t in range(ntab):
        out.append(f"CREATE TABLE t{t} (id INTEGER PRIMARY KEY, a INTEGER, b REAL, c TEXT, d BLOB);")
    out.append("CREATE TABLE plain (x, y);")  # (rowids of its own)
    ids = [0] * ntab
    in_txn = False
    for _ in range(r.choice([20, 60])):
        t = r.randrange(ntab)
        k = r.random()
        if k < 0.6:
            n = r.choice([1, 3, 50, 1000, 1000, 20000])
            big = r.random() < 0.15
            rows = []
            for _ in range(n):
                ids[t] += r.choice([1, 1, 1, 2, 7])
                size = r.choice([0, 3, 20, 200]) if not big else r.choice([3000, 4070, 4090, 5000, 9000, 20000])
                text = (chr(97 + ids[t] % 26) * size) if size else ""
                blob = "NULL" if r.random() < 0.7 else "X'" + "ab" * r.choice([1, 10, 2100]) + "'"
                rows.append(f"({ids[t]}, {r.randrange(-5, 1000)}, {r.random() * 100!r}, '{text}', {blob})")
                if big and len(rows) >= 40:
                    break
            out.append(f"INSERT INTO t{t} VALUES " + ", ".join(rows) + ";")
        elif k < 0.7:
            out.append(f"UPDATE t{t} SET a = a + 1, c = c || 'u' WHERE id % {r.choice([2, 5, 50])} = 0;")
        elif k < 0.78:
            lo = r.randrange(max(1, ids[t] + 1))
            out.append(f"DELETE FROM t{t} WHERE id BETWEEN {lo} AND {lo + r.choice([0, 10, 3000])};")
        elif k < 0.84:
            out.append(f"INSERT INTO plain SELECT a, c FROM t{t} WHERE id % 3 = 0;")
        elif k < 0.88:
            out.append(f"DELETE FROM plain WHERE rowid % {r.choice([2, 7])} = 1;")
        elif k < 0.92:
            out.append(f"SELECT count(*), sum(a), sum(length(c)) FROM t{t};")
        elif not in_txn:
            out.append("BEGIN;")
            in_txn = True
        else:
            out.append(r.choice(["COMMIT;", "COMMIT;", "ROLLBACK;"]))
            in_txn = False
    if in_txn:
        out.append("COMMIT;")
    for t in range(ntab):
        out.append(f"SELECT count(*), sum(a), sum(length(c)), sum(length(d)) FROM t{t};")
    return "\n".join(out) + "\n"


def run(binary, script, method, d, threads):
    # (grouped commits end a group after 2 ms: by the clock, the same method then writes another
    # file now and then, 1 run of 40 of one load; waiting SELECTs on several threads change no file,
    # but keep the runs alike)
    env = dict(os.environ, MINIDB_ROW_WRITE=method, MINIDB_COMMITS="single", MINIDB_STATEMENTS="serial")
    env.update(EXTRA)
    if threads:
        env["MINIDB_THREADS"] = str(threads)
    p = subprocess.run([binary, "--json", os.path.join(d, "x.db")], input=script.encode("utf-8"), capture_output=True,
                       env=env, timeout=900, cwd=d)
    return p.stdout, p.returncode, p.stderr.decode("utf-8", "replace")


def files_of(d):
    return sorted(f for f in os.listdir(d) if os.path.isfile(os.path.join(d, f)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--loads", type=int, default=6)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--threads", type=int, default=0)
    ap.add_argument("--env", action="append", default=[], help="NAME=VALUE for every run (may be repeated)")
    ap.add_argument("--only-loads", action="store_true", help="no test files and scripts")
    ap.add_argument("--keep", help="copy the folders of the last script that differs here")
    ap.add_argument("files", nargs="*")
    args = ap.parse_args()
    binary = os.path.abspath(args.bin)
    EXTRA.update(kv.split("=", 1) for kv in args.env)
    scripts = []
    files = args.files or (sorted(glob.glob(os.path.join(ROOT, "tests", "stage*", "*.test"))) +
                           sorted(glob.glob(os.path.join(ROOT, "unittests", "sql", "*.sql"))))
    if args.only_loads:
        files = []
    for path in files:
        if path.endswith(".sql"):
            with open(path, encoding="utf-8") as f:
                scripts.append((os.path.relpath(path, ROOT), f.read()))
        else:
            stmts = statements(path)
            if stmts:
                scripts.append((os.path.relpath(path, ROOT), "\n".join(stmts) + "\n"))
    for i in range(args.loads):
        scripts.append((f"load {args.seed + i}", load(args.seed + i)))
    bad = same = unrepeatable = 0
    total = 0
    for name, script in scripts:
        with tempfile.TemporaryDirectory() as top:
            # (values before and after cells: a script that depends on the time shows it between them)
            d, keep = os.path.join(top, "run"), [os.path.join(top, k) for k in ("values", "values2", "cells")]
            results = {}
            for method, aside in (("values", keep[0]), ("cells", keep[2]), ("values", keep[1])):
                os.mkdir(d)
                results[aside] = run(binary, script, method, d, args.threads)
                os.rename(d, aside)
            (out_a, rc_a, err_a), (out_a2, _, _), (out_b, rc_b, err_b) = results[keep[0]], results[keep[1]], results[keep[2]]

            def equal(x, y):
                if files_of(x) != files_of(y):
                    return False
                return all(filecmp.cmp(os.path.join(x, f), os.path.join(y, f), shallow=False) for f in files_of(x))

            if not equal(keep[0], keep[1]) or out_a != out_a2:
                unrepeatable += 1
                print(f"not repeatable: {name}")
                continue
            total += sum(os.path.getsize(os.path.join(keep[0], f)) for f in files_of(keep[0]))
            if rc_b != rc_a or err_b != err_a:
                bad += 1
                print(f"DIFF {name}: exit status {rc_a}/{rc_b}, standard error with cells: {err_b[:1500]}")
            elif out_a != out_b:
                bad += 1
                print(f"DIFF {name}: the answers differ")
            elif not equal(keep[0], keep[2]):
                bad += 1
                print(f"DIFF {name}: the files differ ({files_of(keep[0])} / {files_of(keep[2])})")
                if args.keep:
                    shutil.rmtree(args.keep, ignore_errors=True)
                    shutil.copytree(top, args.keep)
                    with open(os.path.join(args.keep, "script.sql"), "w", encoding="utf-8") as f:
                        f.write(script)
            else:
                same += 1
    print(f"{len(scripts)} scripts: {same} with the same files and answers ({total >> 20} MB compared), {bad} differ, "
          f"{unrepeatable} not repeatable with one method (left out)")
    sys.exit(1 if bad or not same else 0)


if __name__ == "__main__":
    main()
