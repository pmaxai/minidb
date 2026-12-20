#!/usr/bin/env python3
"""Randomized transaction probe against Python's sqlite3 (SPEC stage 6,
hard rule 2): BEGIN / COMMIT / ROLLBACK (also out of place), statements
that fail inside and outside transactions (a failing statement undoes
only itself; the transaction stays open), DDL inside transactions
(CREATE/DROP TABLE and INDEX, ALTER TABLE ADD COLUMN / RENAME), on a
database file, and a reopen at the end (an open transaction is rolled
back when the input ends). After every statement: did it fail (both or
neither), and the contents of both tables.

usage: tools/probe_txn.py [--bin ./minidb] [--seed 1] [--statements 400]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def statement(r, state):
    k = r.random()
    if k < 0.12:
        return "BEGIN;"
    if k < 0.2:
        return "COMMIT;"
    if k < 0.27:
        return "ROLLBACK;"
    if k < 0.55:
        rows = ", ".join(f"({r.randint(1, 40)}, {r.choice(['NULL', str(r.randint(0, 9))])}, "
                         f"'{r.choice('abc')}{r.randint(0, 3)}')" for _ in range(r.randint(1, 3)))
        return f"INSERT {r.choice(['', '', 'OR IGNORE ', 'OR REPLACE '])}INTO t (id, n, s) VALUES {rows};"
    if k < 0.68:
        return f"UPDATE t SET n = {r.choice(['n + 1', 'NULL', str(r.randint(0, 9)), 'id'])} WHERE id {r.choice(['<', '>', '='])} {r.randint(0, 40)};"
    if k < 0.76:
        return f"DELETE FROM t WHERE n {r.choice(['=', '>', 'IS'])} {r.choice(['NULL', str(r.randint(0, 9))])};"
    if k < 0.82:
        return f"INSERT INTO u SELECT id, s FROM t WHERE id % {r.randint(2, 5)} = 0;"
    if k < 0.86:
        return r.choice(["CREATE INDEX IF NOT EXISTS t_n ON t (n);", "DROP INDEX IF EXISTS t_n;",
                         "CREATE UNIQUE INDEX IF NOT EXISTS u_s ON u (s);", "DROP INDEX IF EXISTS u_s;"])
    if k < 0.9 and state["extra"] < 2:
        state["extra"] += 1
        return f"ALTER TABLE t ADD COLUMN e{state['extra']} INTEGER DEFAULT {r.randint(0, 5)};"
    if k < 0.93:
        return r.choice(["DROP TABLE IF EXISTS u;", "CREATE TABLE IF NOT EXISTS u (k INTEGER, s TEXT);"])
    return "SELECT count(*) FROM t;"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--statements", type=int, default=400)
    args = ap.parse_args()
    r = random.Random(args.seed)
    work = tempfile.mkdtemp(prefix="minidb-txn-")
    mdb, sdb = os.path.join(work, "m.db"), os.path.join(work, "s.db")
    state = {"extra": 0}
    stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, n INTEGER CHECK (n < 9), s TEXT NOT NULL);",
             "CREATE TABLE u (k INTEGER, s TEXT);"]
    stmts += [statement(r, state) for _ in range(args.statements)]
    show = ["SELECT * FROM t ORDER BY id;", "SELECT * FROM u ORDER BY rowid;"]
    script = []
    for st in stmts:
        script += [st] + show
    out = subprocess.run([args.bin, "--json", mdb], input="\n".join(script) + "\n", capture_output=True,
                         text=True).stdout.strip().split("\n")
    db = sqlite3.connect(sdb, isolation_level=None)
    bad = 0

    def contents(q):
        try:
            return [list(x) for x in db.execute(q)]
        except sqlite3.Error:
            return None

    for i, st in enumerate(stmts):
        m = json.loads(out[3 * i])
        try:
            db.execute(st)
            ok = True
        except sqlite3.Error:
            ok = False
        mine = [json.loads(out[3 * i + 1 + j]) for j in range(2)]
        ref = [contents(q) for q in show]
        got = [x.get("rows") if x.get("ok") else None for x in mine]
        if bool(m.get("ok")) != ok or got != ref:
            bad += 1
            print("DIFF", i, st, "| ok", m.get("ok"), "vs", ok, "|", (m.get("error") or {}).get("message", ""))
            if got != ref:
                print("   minidb", [g[:5] if g else g for g in got], "\n   sqlite", [x[:5] if x else x for x in ref])
            break
    # the end of input rolls back an open transaction: reopen both
    if db.in_transaction:
        db.execute("ROLLBACK;")
    db.close()
    if not bad:
        reopen = subprocess.run([args.bin, "--json", mdb], input="\n".join(show) + "\n", capture_output=True,
                                text=True).stdout.strip().split("\n")
        db = sqlite3.connect(sdb)
        got = [json.loads(x).get("rows") if json.loads(x).get("ok") else None for x in reopen]
        ref = [contents(q) for q in show]
        if got != ref:
            bad += 1
            print("DIFF after reopen\n   minidb", got, "\n   sqlite", ref)
    print(f"{len(stmts)} statements, {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
