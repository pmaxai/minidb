#!/usr/bin/env python3
"""Keyword searches between INSERTs, UPDATEs and DELETEs (fts_build.c
keeps the posting index up to date row by row): random statements on fts5
tables, the answers of text_index method postings against method scan,
which has no index. Few or many rows changed at once, gaps that grow until
the index is packed, rows put back, transactions rolled back, branches.

With --file, the postings side runs the statements in one process after
the other on a database file, a few each: most questions are then answered
with the index stored in the file, without reading the table (fts_cold.c;
use a build with small limits, tools/small_limits.sh, or --rows 20000).

  tools/probe_fts_change.py [--bin ./minidb] [--rounds N] [--seed N] [--steps N] [--file] [--rows N]
"""
import argparse
import json
import os
import random
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def make(r, steps, rows):
    words = ["w%d" % i for i in range(r.choice([8, 40, 400]))] + ["apple", "apply", "apt", "banana", "band"]
    weights = [1 / (i + 1) for i in range(len(words))]
    two = r.random() < 0.5
    cols = "title, body" + (", note UNINDEXED" if r.random() < 0.3 else "")
    ncol = cols.count(",") + 1 if two else 1
    if not two:
        cols = "body"

    def text():
        if r.random() < 0.03:
            return "NULL"
        return "'" + " ".join(r.choices(words, weights, k=r.choice([0, 1, 3, 8, 30]))) + "'"

    def values():
        return ", ".join(text() for _ in range(ncol))

    def query():
        w = lambda: r.choices(words, weights)[0]
        q = r.choice([w, lambda: w() + " " + w(), lambda: f'"{w()} {w()}"', lambda: f"{w()} OR {w()}", lambda: f"{w()} NOT {w()}",
                      lambda: "ap*", lambda: "w1*", lambda: f"NEAR({w()} {w()}, 3)", lambda: f'"{w()} {w()} {w()}"', lambda: "^" + w(),
                      lambda: f"{w()} AND ({w()} OR ba*)", lambda: f"{names[-1]} : {w()}"])()
        tail = r.choice(["ORDER BY rank LIMIT 5", "ORDER BY rank, rowid LIMIT 20", "ORDER BY rowid", "ORDER BY rowid DESC LIMIT 3"])
        c, m, x = names[-1], f"f MATCH '{q}'", r.random()
        if x < 0.55:
            return f"SELECT rowid, round(bm25(f), 9) FROM f WHERE {m} {tail};"
        if x < 0.65:
            return f"SELECT count(*), sum(rowid) FROM f WHERE {m};"
        return r.choice([
            f"SELECT rowid, highlight(f, 0, '[', ']') FROM f WHERE {m} ORDER BY rank, rowid LIMIT 4;",
            f"SELECT rowid, round(bm25(f, 2.0, 0.5), 9) AS s FROM f WHERE {m} ORDER BY s, rowid LIMIT 7;",
            f"SELECT rowid, length({c}), round(rank, 9) FROM f WHERE {m} AND rowid < {n // 2} ORDER BY rank, rowid LIMIT 5;",
            f"SELECT rowid, round(rank, 9) FROM f WHERE {m} AND {c} MATCH '{w()}' ORDER BY rank, rowid LIMIT 5;",
            f"SELECT rowid, {c} FROM f WHERE {c} MATCH '{w()}' ORDER BY rowid LIMIT 9;",
            f"WITH k AS (SELECT rowid AS id, rank AS s FROM f WHERE {m} ORDER BY rank LIMIT 10) SELECT k.id, f.{c}, round(s, 9) FROM k JOIN f "
            "ON f.rowid = k.id ORDER BY s, k.id;",
            f"SELECT f.rowid, o.v, round(rank, 9) FROM f JOIN o ON o.id = f.rowid WHERE {m} ORDER BY f.rowid LIMIT 20;",
            f"SELECT o.id, count(f.rowid) FROM o LEFT JOIN f ON f.rowid = o.id WHERE o.id < 9 GROUP BY o.id;",
            f"SELECT {c}, count(*) FROM f WHERE {m} GROUP BY {c} ORDER BY 2 DESC, 1 LIMIT 5;",
            f"SELECT rowid, {c} FROM f WHERE rowid IN ({r.randint(1, n)}, {r.randint(1, n)});",
            f"SELECT count(*) FROM f WHERE {c} LIKE '%{w()}%';",
            f"SELECT (SELECT count(*) FROM f WHERE {m}), (SELECT max(rowid) FROM f);",
        ])

    names = [c.split()[0] for c in cols.split(", ")]
    n = rows or r.choice([5, 60, 600, 3000])
    out = [f"CREATE VIRTUAL TABLE f USING fts5({cols});"]
    out += ["INSERT INTO f (%s) VALUES %s;" % (", ".join(names), ", ".join("(" + values() + ")" for _ in range(min(n - i, 500))))
            for i in range(0, n, 500)]
    out.append("CREATE TABLE o (id INTEGER PRIMARY KEY, v);")
    out.append("WITH RECURSIVE s(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM s WHERE value < 100) "
               "INSERT INTO o SELECT value * 3, 'v' || value FROM s;")
    out.append(query())
    depth = branches = 0
    for _ in range(steps):
        some = r.choice([f"rowid = {r.randint(1, n)}", f"rowid IN ({r.randint(1, n)}, {r.randint(1, n)}, {r.randint(1, n)})",
                         f"rowid % {r.choice([3, 50, 211])} = 1", f"rowid BETWEEN {r.randint(1, n)} AND {r.randint(1, n)}",
                         f"rowid > {n - r.randint(0, 30)}", f"f MATCH '{r.choice(words)}'"])
        x = r.random()
        if x < 0.25:
            out.append(f"INSERT INTO f ({', '.join(names)}) VALUES ({values()});")
        elif x < 0.5:
            out.append(f"UPDATE f SET {r.choice(names)} = {text()} WHERE {some};")
        elif x < 0.72:
            out.append(f"DELETE FROM f WHERE {some};")
        elif x < 0.78:
            out.append(f"INSERT INTO f (rowid, {', '.join(names)}) VALUES ({r.randint(1, 2 * n)}, {values()});") # (may fail: exists)
        elif x < 0.84:
            out.append(["BEGIN;", r.choice(["ROLLBACK;", "COMMIT;"])][depth])
            depth ^= 1
        elif x < 0.87 and not depth:
            out.append(f"CREATE BRANCH b{branches};")
            branches += 1
        elif x < 0.92 and not depth and branches:
            out.append(r.choice([f"USE BRANCH b{r.randrange(branches)};", "USE BRANCH main;"]))
        for _ in range(r.choice([0, 1, 3])):
            out.append(query())
    return out


def in_file(r, binary, sql):
    """The statements' answers from many processes on one file."""
    out, i, branch = [], 0, "main"
    with tempfile.TemporaryDirectory() as d:
        while i < len(sql):
            part, n, open_txn = [], r.choice([1, 1, 2, 5, 20]), False
            while i < len(sql) and (open_txn or len(part) < n or (i < 12 and sql[i].startswith("INSERT"))):
                part.append(sql[i])
                open_txn = open_txn and sql[i] not in ("COMMIT;", "ROLLBACK;") or sql[i] == "BEGIN;"
                i += 1
            head = [] if branch == "main" else [f"USE BRANCH {branch};"]
            for x in part:
                if x.startswith("USE BRANCH"):
                    branch = x[11:-1]
            p = subprocess.run([binary, "--json", os.path.join(d, "f.db")], input="\n".join(head + part).encode(), capture_output=True,
                               env=dict(os.environ, MINIDB_TEXT_INDEX="postings"))
            if p.returncode not in (0, 1):
                sys.exit(f"exit {p.returncode}\n{p.stderr.decode()[-3000:]}\n{part}")
            out += [json.loads(x) for x in p.stdout.splitlines()][len(head):]
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=40)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--steps", type=int, default=80)
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    total = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        sql = make(random.Random(seed), a.steps, a.rows)
        res = []
        for method in ("postings", "scan"):
            if a.file and method == "postings":
                res.append(in_file(random.Random(seed), a.bin, sql))
                continue
            p = subprocess.run([a.bin, "--json"], input="\n".join(sql).encode(), capture_output=True,
                               env=dict(os.environ, MINIDB_TEXT_INDEX=method))
            if p.returncode not in (0, 1):
                sys.exit(f"seed {seed} {method}: exit {p.returncode}\n{p.stderr.decode()[-3000:]}")
            res.append([json.loads(x) for x in p.stdout.splitlines()])
        if len(res[0]) != len(res[1]) or len(res[0]) != len(sql):
            sys.exit(f"seed {seed}: {len(res[0])} and {len(res[1])} answers to {len(sql)} statements")
        for i, (x, y) in enumerate(zip(*res)):
            total += 1
            failed += not y["ok"]
            if a.file and not x["ok"] and not y["ok"]: # (counted per process)
                x["error"]["line"] = y["error"]["line"]
            if x != y:
                open("/tmp/probe_fts_change.sql", "w").write("\n".join(sql[:i + 1]))
                sys.exit(f"seed {seed}, statement {i}: {sql[i][:300]}\n{str(x)[:600]}\n{str(y)[:600]}\n(/tmp/probe_fts_change.sql)")
    print(f"{total} statements ({failed} refused), 0 differ")


if __name__ == "__main__":
    main()
