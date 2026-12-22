#!/usr/bin/env python3
"""Conflict resolution (lang_conflict.html) against Python's sqlite3:
random INSERT/UPDATE with OR FAIL (rows before the failing one stay), OR
ROLLBACK (an open transaction is rolled back), OR ABORT / IGNORE /
REPLACE and plain ones, DELETE, upserts, BEGIN/COMMIT/ROLLBACK, over a
table whose constraints (INTEGER PRIMARY KEY, UNIQUE of one or two
columns, NOT NULL, CHECK) have random ON CONFLICT actions of their own;
after every statement the error/no error, changes() and the whole table.
Every third seed works on a file that is reopened half way. Exit 1 on a
difference.

usage: tools/probe_conflict.py [SEED] [BIN] [ROUNDS]"""
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ACTIONS = ["FAIL", "ROLLBACK", "ABORT", "IGNORE", "REPLACE"]


def table(r):
    own = r.random() < 0.8

    def oc():
        return " ON CONFLICT " + r.choice(ACTIONS + ["REPLACE", "IGNORE"]) if own and r.random() < 0.6 else ""

    cols = ["id INTEGER" + ("" if r.random() < 0.2 else " PRIMARY KEY" + oc())]
    cols.append("a INT" + (" UNIQUE" + oc() if r.random() < 0.8 else ""))
    cols.append("b INT" + (" NOT NULL" + oc() if r.random() < 0.8 else "") + r.choice(["", " DEFAULT 7"]))
    cols.append("c INT" + r.choice(["", " CHECK (c < 50)"]) + (" UNIQUE" + oc() if r.random() < 0.3 else ""))
    if r.random() < 0.4:
        cols.append("UNIQUE (b, c)" + oc())
    if r.random() < 0.2:
        cols.append("CHECK (a <> 9)" + oc())
    return "CREATE TABLE t (%s);" % ", ".join(cols)


def statements(r, n):
    out, in_txn = [], False

    def num(lo, hi, null=0.15):
        return "NULL" if r.random() < null else str(r.randint(lo, hi))

    for i in range(n):
        k = r.random()
        mode = r.choice(["", "", "", "OR FAIL ", "OR ROLLBACK ", "OR ABORT ", "OR IGNORE ", "OR REPLACE "])
        if i == n // 2 and in_txn:
            out.append("COMMIT;")
            in_txn = False
        elif k < 0.08:
            out.append("BEGIN;" if not in_txn else r.choice(["COMMIT;", "ROLLBACK;"]))
            in_txn = not in_txn
        elif k < 0.55:
            rows = ", ".join("(%s, %s, %s, %s)" % (num(1, 30, 0.5), num(0, 15, 0.1), num(0, 9), num(0, 60, 0.05))
                             for _ in range(r.choice([1, 1, 2, 4, 4, 20])))
            up = r.choice(["", "", "", "", "", " ON CONFLICT DO NOTHING"])
            out.append("INSERT %sINTO t VALUES %s%s;" % (mode, rows, up))
        elif k < 0.85:
            what = r.choice(["a = a + %d" % r.randint(-3, 3), "b = b + 1", "c = %s" % num(0, 60), "id = id + %d" % r.randint(-2, 2),
                             "b = NULL", "a = 5, c = c + 1"])
            out.append("UPDATE %st SET %s WHERE id %% %d = 0;" % (mode, what, r.randint(1, 3)))
        else:
            out.append("DELETE FROM t WHERE a > %d;" % r.randint(5, 15))
        out.append("SELECT changes(), (SELECT group_concat(quote(rowid) || quote(id) || quote(a) || quote(b) || quote(c), ' ') "
                   "FROM (SELECT rowid, * FROM t ORDER BY rowid));")
    return out


def answers(binary, parts):
    if len(parts) == 1:
        args = [[]]
    else:
        d = tempfile.mkdtemp()
        args = [[os.path.join(d, "t.db")]] * 2
    lines = []
    for p, a in zip(parts, args):
        r = subprocess.run([binary, "--json"] + a, input="\n".join(p) + "\n", capture_output=True, text=True, check=False)
        lines += r.stdout.splitlines()
        if r.returncode:
            print(r.stderr[-2000:])
    return lines


def main():
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    binary = sys.argv[2] if len(sys.argv) > 2 else "./minidb"
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 50
    bad = total = 0
    for sd in range(seed, seed + rounds):
        r = random.Random(sd)
        stmts = [table(r)] + statements(r, 60)
        half = len(stmts)
        if sd % 3 == 0:
            half = next(i for i in range(len(stmts) // 2, len(stmts)) if stmts[i].startswith("SELECT"))
            opened = sum(s == "BEGIN;" for s in stmts[:half + 1]) - sum(s in ("COMMIT;", "ROLLBACK;") for s in stmts[:half + 1])
            half = len(stmts) if opened else half + 1
        parts = [stmts] if half == len(stmts) else [stmts[:half], stmts[half:]]
        out = answers(binary, parts)
        db = sqlite3.connect(":memory:", isolation_level=None)
        if len(out) != len(stmts):
            print("seed", sd, len(out), "answers for", len(stmts), "statements")
            bad += 1
        fresh = False
        for i, (s, o) in enumerate(zip(stmts, out)):
            total += 1
            g = json.loads(o)
            try:
                want, ok = [list(x) for x in db.execute(s.rstrip(";"))], True
            except sqlite3.Error as e:
                want, ok = str(e), False
            if len(parts) == 2 and i >= half and not fresh:
                fresh = "INTO t" in s or s.startswith(("UPDATE", "DELETE"))
                if ok and "rows" in g and not fresh:
                    want[0][0] = g["rows"][0][0]  # (changes() of the process before)
            if ok != g["ok"] or (ok and "rows" in g and want != g["rows"]):
                bad += 1
                if bad <= 3:
                    print("DIFF seed %d statement %d\n%s\n  before: %s\n  %s\n  sqlite %s\n  minidb %s" %
                          (sd, i, stmts[0], json.loads(out[i - 2]).get("rows"), "\n  ".join(stmts[max(1, i - 1):i + 1]), want, g))
                break
    print("statements", total, "bad", bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
