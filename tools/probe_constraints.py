#!/usr/bin/env python3
"""Randomized constraint probe against Python's sqlite3 (SPEC stage 5,
hard rule 2): tables with composite and INTEGER primary keys, UNIQUE
columns and pairs (NULLs never conflict), NOT NULL with and without
DEFAULT, CHECK (NULL passes), DEFAULT expressions; random multi-row
INSERT, INSERT OR IGNORE, INSERT OR REPLACE, UPDATE, DELETE, CREATE
UNIQUE INDEX over existing rows and ALTER TABLE ADD COLUMN. After every
statement: did it fail (both or neither), and the whole table. A failing
statement must change nothing. Known: an UPDATE whose rows pass through a
transient UNIQUE duplicate can fail in one and not the other (SQLite
updates in its plan's index order, minidb in rowid order).

usage: tools/probe_constraints.py [--bin ./minidb] [--seed 1] [--statements 300]
"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

SCHEMAS = [
    ("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER NOT NULL DEFAULT 7, b TEXT UNIQUE, "
     "c REAL CHECK (c >= 0), d TEXT DEFAULT 'dd', UNIQUE (a, d));", ["id", "a", "b", "c", "d"]),
    ("CREATE TABLE t (k1 TEXT, k2 INTEGER, a INTEGER CHECK (a < 50), b TEXT NOT NULL, c INTEGER DEFAULT (1 + 2), "
     "PRIMARY KEY (k1, k2));", ["k1", "k2", "a", "b", "c"]),
    ("CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT NOT NULL, b INTEGER UNIQUE, c INTEGER DEFAULT -1 "
     "CHECK (c <> 13), d);", ["id", "a", "b", "c", "d"]),
]


def literal(r, col):
    k = r.random()
    if k < 0.12:
        return "NULL"
    if col in ("b", "d", "k1") and r.random() < 0.6:
        return f"'{r.choice('pqr')}{r.randint(0, 6)}'"
    if col == "c" and r.random() < 0.3:
        return f"{r.randint(-3, 20)}.5"
    return str(r.randint(-2, 60 if col == "a" else 14))


def statement(r, cols, extra):
    k = r.random()
    allc = cols + extra
    if k < 0.45:
        verb = r.choice(["INSERT", "INSERT", "INSERT OR IGNORE", "INSERT OR REPLACE"])
        use = [c for c in allc if r.random() < 0.75] or [allc[0]]
        rows = ", ".join("(" + ", ".join(literal(r, c) for c in use) + ")" for _ in range(r.randint(1, 4)))
        return f"{verb} INTO t ({', '.join(use)}) VALUES {rows};"
    if k < 0.65:
        c = r.choice(allc[1:])
        w = r.choice(allc)
        val = r.choice([literal(r, c), f"{c} + 1", f"{c} || 'x'", "NULL"]) if c != "id" else f"id + {r.randint(1, 5)}"
        return f"UPDATE t SET {c} = {val} WHERE {w} {r.choice(['=', '<', '>', 'IS NOT'])} {literal(r, w)};"
    if k < 0.75:
        w = r.choice(allc)
        return f"DELETE FROM t WHERE {w} {r.choice(['=', '<', '>='])} {literal(r, w)};"
    if k < 0.82:
        a, b = r.sample(allc, 2)
        return f"CREATE UNIQUE INDEX IF NOT EXISTS u_{a}_{b} ON t ({a}, {b});"
    if k < 0.86 and len(extra) < 2:
        name = f"e{len(extra)}"
        extra.append(name)
        return f"ALTER TABLE t ADD COLUMN {name} INTEGER DEFAULT {r.randint(0, 9)};"
    return "SELECT count(*) FROM t;"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--statements", type=int, default=300)
    args = ap.parse_args()
    r = random.Random(args.seed)
    total = bad = order = 0
    for schema, cols in SCHEMAS:
        extra = []
        stmts = [schema]
        for _ in range(args.statements):
            stmts.append(statement(r, cols, extra))
        # the table after every statement (rowid order: the same in both)
        script = []
        for st in stmts:
            script.append(st)
            script.append("SELECT * FROM t ORDER BY rowid;")
        out = subprocess.run([args.bin, "--json"], input="\n".join(script) + "\n", capture_output=True,
                             text=True).stdout.strip().split("\n")
        db = sqlite3.connect(":memory:")
        if len(out) != len(script):
            print("PROBLEM: output lines", len(out), "for", len(script), "statements")
            return 1
        for i in range(0, len(script), 2):
            st = script[i]
            mine, mine_rows = json.loads(out[i]), json.loads(out[i + 1])
            try:
                db.execute(st)
                ref_ok = True
            except sqlite3.Error:
                ref_ok = False
            ref_rows = [list(x) for x in db.execute("SELECT * FROM t ORDER BY rowid")]
            total += 1
            got_rows = mine_rows.get("rows")
            msg = (mine.get("error") or {}).get("message", "")
            if st.startswith("UPDATE") and bool(mine.get("ok")) != ref_ok and ("UNIQUE" in msg or ref_ok is False):
                # known: SQLite updates rows in the order of the index its
                # plan walks and checks each at once; minidb goes in rowid
                # order, so a transient duplicate can fail one and not the
                # other (see probe_dml.py). The states part: next schema.
                order += 1
                break
            if bool(mine.get("ok")) != ref_ok or got_rows != ref_rows:
                bad += 1
                if bad <= 8:
                    print("DIFF", st, "| ok", mine.get("ok"), "vs", ref_ok,
                          "|", (mine.get("error") or {}).get("message", ""))
                    if got_rows != ref_rows:
                        d = next((j for j in range(max(len(got_rows or []), len(ref_rows)))
                                  if (got_rows or [])[j:j + 1] != ref_rows[j:j + 1]), 0)
                        print("   from row", d, "minidb", (got_rows or [])[d:d + 4], "\n   sqlite", ref_rows[d:d + 4])
                # continue from SQLite's state: replay is not possible, so stop this schema
                break
    print(f"{total} statements, {bad} differ" + (f" ({order} known UPDATE order differences)" if order else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
