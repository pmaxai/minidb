#!/usr/bin/env python3
"""Recall of approximate vector search (vector_index method ivf_est, or
--method) on many kinds of data, against exact answers.

Tables of 9000 to 30000 vectors: clusters of several sizes and widths, no
clusters at all, one tight ball, many exact duplicates, few non-zero
dimensions, norms that differ a lot (l2), 16 to 400 dimensions; queries
like the rows, between them, or unlike anything there; filters that keep
from 60% to 6% of the rows, also ones that go along with the clusters;
the rows are searched as built, after inserting half as many more, after
updates and deletes of many rows and then of single ones (which also leave
NULLs, reals and text among the integers that the filters test). Every
answer must have as many rows as the exact one, in order, with the right
distances, and the mean recall of each group of queries (a table, state and
kind of query) must reach the target; groups below it are printed. --file:
in a database file, each group in a new process, which searches with the
index in the file until it has read the table.

  tools/probe_recall.py [--bin ./minidb] [--rounds N] [--seed N] [--method M] [--file]
"""
import argparse
import json
import os
import subprocess
import sys

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def rows(r, kind, n, d):
    if kind == "uniform":
        x = r.normal(size=(n, d))
    elif kind == "ball":
        x = r.normal(size=d) * 3 + r.normal(size=(n, d)) * 0.01
    elif kind == "sparse":
        x = np.zeros((n, d))
        for i in range(n):
            x[i, r.choice(d, 4, replace=False)] = r.uniform(0.2, 1, 4)
    elif kind == "duplicates":
        x = r.normal(size=(n // 20, d))[r.integers(n // 20, size=n)]
    else:
        c = int(r.choice([5, 60, 300, 1500]))
        width = float(r.choice([0.05, 0.3, 0.6, 1.0]))
        size = r.dirichlet(np.full(c, r.choice([0.3, 10.0])))
        x = r.normal(size=(c, d))[r.choice(c, n, p=size)] + width * r.normal(size=(n, d)) * r.uniform(0.5, 1.5, (n, 1))
    if kind == "norms":
        x *= r.lognormal(0, 1, (n, 1))
    return x.astype(np.float32)


def lit(v):
    return "'[" + ",".join("%.7g" % a for a in v) + "]'"


class Engine:
    def __init__(self, binary, env, db=None):
        self.p = subprocess.Popen([binary, "--json"] + ([db] if db else []), stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=dict(os.environ, **env))

    def run(self, sqls):
        out = []
        for i in range(0, len(sqls), 5): # (what fits into the pipes both ways)
            part = sqls[i:i + 5]
            self.p.stdin.write(("\n".join(part) + "\n").encode())
            self.p.stdin.flush()
            for q in part:
                line = self.p.stdout.readline()
                if not line:
                    sys.exit(f"the program ended: {q[:200]}")
                a = json.loads(line)
                if not a["ok"]:
                    sys.exit(f"{a} for {q[:200]}")
                out.append(a.get("rows"))
        return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--method", default="ivf_est")
    ap.add_argument("--queries", type=int, default=30)
    ap.add_argument("--file", action="store_true")
    a = ap.parse_args()
    groups = low = through = 0
    tmp = f"/tmp/probe_recall_{os.getpid()}.f32"
    for seed in range(a.seed, a.seed + a.rounds):
        r = np.random.default_rng(seed)
        kind = str(r.choice(["clusters", "clusters", "norms", "uniform", "ball", "sparse", "duplicates"]))
        d, n = int(r.choice([16, 64, 100, 384, 400])), int(r.integers(9000, 30000))
        metric = "l2" if kind == "norms" else str(r.choice(["cosine", "l2"]))
        x = rows(r, kind, n + n // 2, d)
        x.tofile(tmp)
        db = f"/tmp/probe_recall_{os.getpid()}.db" if a.file else None
        if db and os.path.exists(db):
            os.unlink(db)
        e = Engine(a.bin, {"MINIDB_VECTOR_RECALL": "0.95"}, db)
        e.run([f"CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, v VECTOR({d}));",
               f"INSERT INTO t SELECT n, n * 7919 % 100, v FROM read_vectors('{tmp}', {d}) WHERE n < {n};",
               f"CREATE VECTOR INDEX tv ON t (v) METRIC {metric} USING {a.method};"])
        for state in ("built", "grown", "changed", "a few more"):
            if state == "grown":
                e.run([f"INSERT INTO t SELECT n, n * 7919 % 100, v FROM read_vectors('{tmp}', {d}) WHERE n >= {n} AND n < {n + n // 4};",
                       f"INSERT INTO t SELECT n, n * 7919 % 100, v FROM read_vectors('{tmp}', {d}) WHERE n >= {n + n // 4};"])
            elif state == "changed":
                e.run(["DELETE FROM t WHERE id % 7 = 3;", f"UPDATE t SET v = (SELECT v FROM t AS o WHERE o.id = {n // 2 // 7 * 7}) "
                       "WHERE id % 500 = 1;", "UPDATE t SET g = 5 WHERE id % 11 = 0;",
                       "UPDATE t SET g = CASE id % 3 WHEN 0 THEN NULL WHEN 1 THEN 4.5 ELSE 'x' END WHERE id % 13 = 0;"])
            elif state == "a few more": # (one by one: the index keeps gaps where rows were)
                for i in r.integers(n, size=60):
                    e.run([str(r.choice([f"DELETE FROM t WHERE id = {i};", f"DELETE FROM t WHERE id = {i};", f"UPDATE t SET g = 5 WHERE id = {i};",
                                         f"UPDATE t SET v = {lit(x[r.integers(n)])} WHERE id = {i};",
                                         f"INSERT INTO t (g, v) VALUES ({i % 100}, {lit(x[i] * 1.01)});"])),
                           f"SELECT id FROM t WHERE g < 50 ORDER BY vec_distance_{metric}(v, {lit(x[i])}) LIMIT 3;"])
            for qk in ("row", "between", "other"):
                if db: # (a process that has not read the table)
                    e.p.stdin.close()
                    e.p.wait()
                    e = Engine(a.bin, {"MINIDB_VECTOR_RECALL": "0.95"}, db)
                k = int(r.choice([1, 10, 10, 50, 200]))
                i, j = r.integers(n, size=(2, a.queries))
                q = x[i] + 0.02 * r.normal(size=(a.queries, d)) * x.std() if qk == "row" else (x[i] + x[j]) / 2
                if qk == "other":
                    q = r.normal(size=(a.queries, d)) * x.std() + x.mean() * 0.5
                where = str(r.choice(["", "", "WHERE g < 60", "WHERE g < 6", "WHERE g >= 6 AND id > 3000",
                                      "WHERE g = 5", "WHERE g < 20 AND id % 2 = 0", "WHERE g IS NOT NULL AND g > 50.5",
                                      f"WHERE vec_distance_l2(v, {lit(x[5])}) > {np.linalg.norm(x[:500] - x[5], axis=1).mean():.6g}"]))
                target = str(r.choice(["0.95", "0.95", "0.8", "0.99"]))
                f = f"vec_distance_{metric}"
                sql = [f"SELECT id, {f}(v, {lit(p)}) AS d FROM t {where} ORDER BY d LIMIT {k};" for p in q]
                got = e.run([f"PRAGMA vector_recall = {target};"] + sql)[1:]
                plan = e.run(["EXPLAIN QUERY PLAN " + sql[0]])[0]
                exact = e.run(["PRAGMA vector_recall = 1;"] + sql)[1:]
                through += any("approximate" in p[3] for p in plan)
                share = []
                for g, w in zip(got, exact):
                    if len(g) != len(w) or len({p[0] for p in g}) != len(g) or [p[1] for p in g] != sorted(p[1] for p in g):
                        print(f"seed {seed}: {len(g)} rows instead of {len(w)}, or a row twice, or not in order: {kind} {metric} {where} k {k}")
                        return 1
                    if not w:
                        share.append(1)
                        continue
                    ids = {p[0] for p in w}
                    if any(p[1] < w[-1][1] * (1 - 1e-6) - 1e-9 and p[0] not in ids for p in g):
                        print(f"seed {seed} {state}: a row that is not in the exact answer: {kind} {metric} {where} k {k}")
                        return 1
                    last = w[-1][1]  # (rows tied with the last one are as good)
                    share.append(sum(p[1] <= last * (1 + 1e-7) + 1e-9 for p in g) / len(w))
                groups += 1
                if np.mean(share) < float(target):
                    low += 1
                    print(f"seed {seed} {state}: {kind} {d} dims n {n} {metric}, {qk} queries, k {k} {where[:40]!r}: recall "
                          f"{np.mean(share):.3f} < {target}; {plan[0][3][60:260]}", flush=True)
        e.p.stdin.close()
    for f in (tmp, db):
        if f and os.path.exists(f):
            os.unlink(f)
    print(f"{groups} groups of {a.queries} queries ({through} approximate), {low} below the target")
    return 0


if __name__ == "__main__":
    sys.exit(main())
