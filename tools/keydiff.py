#!/usr/bin/env python3
"""Unique keys on tables past the size where minidb keeps key lookups
(64+ rows): random INSERT (OR REPLACE / OR IGNORE), upserts, UPDATE,
DELETE, transactions and savepoints vs Python's sqlite3; every answer
and the final tables must match.

usage: tools/keydiff.py [--bin ./minidb] [--seed S] [--n N] [--file]
"""
import argparse, json, os, random, sqlite3, subprocess, tempfile


def lit(r):
    k = r.random()
    if k < 0.1:
        return "NULL"
    if k < 0.5:
        return str(r.randint(0, 400))
    w = r.choice(["ab", "AB", "Ab", "x", "X ", "x", "kk", "KK", "zz"])
    return f"'{w}{r.randint(0, 60)}'"


def stmt(r, txn):
    k = r.random()
    if k < 0.30:
        oc = r.choice(["", " OR REPLACE", " OR IGNORE", ""])
        return f"INSERT{oc} INTO t (a, b, c) VALUES ({lit(r)}, {lit(r)}, {r.randint(0, 9)})"
    if k < 0.40:
        return f"INSERT INTO t (id, a, b, c) VALUES ({r.randint(1, 600)}, {lit(r)}, {lit(r)}, 1)"
    if k < 0.55:
        tgt = r.choice(["(a)", "(b)", "(id)"])
        act = r.choice(["DO NOTHING", "DO UPDATE SET c = c + 1", "DO UPDATE SET a = excluded.b"])
        return f"INSERT INTO t (id, a, b, c) VALUES ({r.randint(1, 600)}, {lit(r)}, {lit(r)}, 0) ON CONFLICT {tgt} {act}"
    if k < 0.68:
        return f"UPDATE{r.choice(['', ' OR REPLACE', ' OR IGNORE'])} t SET {r.choice(['a', 'b'])} = {lit(r)} WHERE id % 37 = {r.randint(0, 36)}"
    if k < 0.76:
        return f"DELETE FROM t WHERE id % 29 = {r.randint(0, 28)}"
    if k < 0.80:
        return "SELECT count(*), count(DISTINCT a), count(DISTINCT b) FROM t"
    if k < 0.90 and not txn[0]:
        txn[0] = True
        return r.choice(["BEGIN", "SAVEPOINT s1"])
    if txn[0]:
        txn[0] = False
        return r.choice(["COMMIT", "ROLLBACK", "RELEASE s1", "ROLLBACK TO s1; RELEASE s1"])
    return f"INSERT INTO t (a, b, c) VALUES ({lit(r)}, {lit(r)}, 5)"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=1500)
    ap.add_argument("--file", action="store_true")
    a = ap.parse_args()
    r = random.Random(a.seed)
    setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a, b TEXT COLLATE NOCASE, c INTEGER, UNIQUE (a))",
             "CREATE UNIQUE INDEX t_b ON t (b COLLATE NOCASE)" if a.seed % 2 else "CREATE UNIQUE INDEX t_b ON t (b)",
             "CREATE UNIQUE INDEX t_ca ON t (c, a)"]
    rows = []
    for i in range(1, 300):
        rows.append(f"({i}, {i * 3}, 'r{i}', {i})")
    setup.append("INSERT INTO t VALUES " + ", ".join(rows))
    txn = [False]
    body = []
    for _ in range(a.n):
        body += stmt(r, txn).split("; ")
    if txn[0]:
        body.append("COMMIT")
    stmts = setup + body + ["SELECT * FROM t ORDER BY id"]
    args = [a.bin, "--json"]
    tmp = None
    if a.file:
        tmp = tempfile.mkdtemp()
        args.append(os.path.join(tmp, "k.db"))
    out = subprocess.run(args, input="".join(s + ";\n" for s in stmts).encode(),
                         capture_output=True).stdout.decode().splitlines()
    con = sqlite3.connect(":memory:", isolation_level=None)
    differ = 0
    for st, line in zip(stmts, out):
        try:
            cur = con.execute(st)
            want = [list(x) for x in cur.fetchall()] if cur.description else None
        except Exception as ex:
            want = "ERROR"
        got = json.loads(line)
        g = got.get("rows") if got.get("ok") else "ERROR"
        if (want == "ERROR") != (g == "ERROR") or (want not in (None, "ERROR") and g != want):
            differ += 1
            if differ <= 5:
                print(f"DIFF {st}: sqlite {str(want)[:150]}, minidb {str(g)[:150]}")
    if len(out) != len(stmts):
        print(f"minidb answered {len(out)} of {len(stmts)} statements")
        differ += 1
    print(f"{len(stmts)} statements, {differ} differ")
    raise SystemExit(1 if differ else 0)


if __name__ == "__main__":
    main()
