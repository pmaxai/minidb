#!/usr/bin/env python3
"""Transactions over a table past the fast-path sizes (6000 rows: column
indexes shared by transaction copies and kept through appends and
DELETEs, column copies, top-k, aggregates over copies) against sqlite3:
BEGIN / COMMIT / ROLLBACK, SAVEPOINT / RELEASE / ROLLBACK TO, single and
multi-row INSERTs, DELETEs of one row, ranges and matches of the indexed
column, UPDATEs of indexed and other columns, and after each change a
query (lookups, IN lists, filters, ORDER BY … LIMIT, GROUP BY). A
database file on odd seeds, memory on even ones.

  tools/probe_txn_big.py [--bin ./minidb] [--seed 1] [--steps 400]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import tempfile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--steps", type=int, default=400)
    a = ap.parse_args()
    r = random.Random(a.seed)
    n = 6000

    def val():
        return r.choice(["NULL", str(r.randint(0, 60)), f"{r.randint(0, 60)}.5", f"'t{r.randint(0, 9)}'"]) if r.random() < 0.1 \
            else str(r.randint(0, 60))

    rows = ", ".join(f"({i}, {r.randint(0, 60)}, {r.random() * 100:.3f}, 's{r.randint(0, 99)}')" for i in range(1, n + 1))
    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, k INTEGER, v REAL, s TEXT)", "CREATE INDEX t_k ON t (k)",
             f"INSERT INTO t VALUES {rows}"]
    stmts = []
    depth = 0
    saves = []
    for _ in range(a.steps):
        x = r.random()
        if x < 0.06 and not depth:
            stmts.append("BEGIN"); depth = 1
        elif x < 0.10 and depth:
            stmts.append(r.choice(["COMMIT", "ROLLBACK"])); depth = 0; saves = []
        elif x < 0.13:
            nm = f"sp{len(saves)}"
            stmts.append(f"SAVEPOINT {nm}"); saves.append(nm)
        elif x < 0.16 and saves:
            nm = r.choice(saves)
            if r.random() < 0.5:
                stmts.append(f"RELEASE {nm}"); saves = saves[:saves.index(nm)]
                if not saves and not depth:
                    pass
            else:
                stmts.append(f"ROLLBACK TO {nm}"); saves = saves[:saves.index(nm) + 1]
        elif x < 0.40:
            stmts.append(r.choice([f"INSERT INTO t (k, v, s) VALUES ({val()}, {r.random() * 100:.3f}, 'n{r.randint(0, 9)}')",
                                   "INSERT INTO t (k, v, s) VALUES " + ", ".join(f"({val()}, {r.random() * 100:.3f}, 'm')" for _ in range(r.randint(2, 5)))]))
        elif x < 0.52:
            lo = r.randint(1, n + 200)
            stmts.append(r.choice([f"DELETE FROM t WHERE id = {lo}", f"DELETE FROM t WHERE id BETWEEN {lo} AND {lo + r.randint(0, 50)}",
                                   f"DELETE FROM t WHERE k = {r.randint(0, 60)} AND v < {r.randint(0, 30)}"]))
        elif x < 0.60:
            stmts.append(r.choice([f"UPDATE t SET k = {val()} WHERE id = {r.randint(1, n)}",
                                   f"UPDATE t SET v = v + 1 WHERE id BETWEEN {(lo := r.randint(1, n))} AND {lo + r.randint(0, 30)}",
                                   f"UPDATE t SET s = 'u' WHERE k = {r.randint(0, 60)}"]))
        q = r.choice([f"SELECT id, k, s FROM t WHERE k = {val()} ORDER BY id",
                      f"SELECT count(*), sum(id) FROM t WHERE k IN ({val()}, {val()}, {val()})",
                      f"SELECT count(*), round(sum(v), 3) FROM t WHERE k > {r.randint(0, 60)} AND v < {r.randint(0, 100)}",
                      f"SELECT id, v FROM t WHERE k BETWEEN {(lo := r.randint(0, 60))} AND {lo + 3} ORDER BY v DESC, id LIMIT 5",
                      "SELECT k % 7, count(*), max(v) FROM t GROUP BY 1 ORDER BY 1",
                      f"SELECT id FROM t ORDER BY v, id LIMIT {r.randint(1, 8)}",
                      "SELECT count(*), min(k), max(k), sum(k) FROM t"])
        stmts.append(q)
    if depth:
        stmts.append("COMMIT")
    path = None
    args = [a.bin, "--json"]
    if a.seed % 2:
        path = os.path.join(tempfile.mkdtemp(), "t.db")
        args.append(path)
    out = subprocess.run(args, input="".join(s + ";\n" for s in setup + stmts), capture_output=True, text=True).stdout.split("\n")
    db = sqlite3.connect(":memory:", isolation_level=None)
    for s in setup:
        db.execute(s)
    bad = total = 0
    for st, line in zip(stmts, out[len(setup):]):
        try:
            ref = [list(x) for x in db.execute(st).fetchall()]
            ok_ref = True
        except sqlite3.Error:
            ref, ok_ref = None, False
        got = json.loads(line) if line else {}
        if not st.startswith("SELECT"):
            if bool(got.get("ok")) != ok_ref:
                bad += 1
                print("DIFF", st, str(got)[:200], ok_ref)
            continue
        total += 1
        if got.get("rows") != ref:
            bad += 1
            if bad < 5:
                print("DIFF", st, str(got.get("rows"))[:200], str(ref)[:200])
    print(f"{total} queries ({'file' if path else 'memory'}), {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
