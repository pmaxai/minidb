#!/usr/bin/env python3
"""Vectors with very large and very small numbers (their squares overflow a
float, or vanish): exact searches with a vector index must give the distances
that searches without one give, also after changes, the default ones most of
them, the distances must be those of method scalar_f64, and nothing may
crash.

usage: tools/probe_vec_huge.py [--bin ./minidb] [--rounds 20] [--seed 1]
"""
import argparse
import json
import os
import random
import subprocess
import sys

SIZES = [["1e38", "-3e38", "1e30", "3.4e38", "1e-40", "1e20"], ["1e17", "-1e17", "3e16"], ["1e14", "-2e14"], ["1e9", "2e9", "-1e9"],
         ["1e6", "-3e6"], ["1e-20", "-1e-19"], ["1e-30", "2e-25"], ["1e12", "1e-12", "5"]]


def script(r):
    dims, n, metric = r.choice([3, 8, 16, 40]), r.choice([300, 3000, 9000]), r.choice(["l2", "cosine"])
    share, odd = r.choice([1, 0.3, 0.001]), r.choice(SIZES)

    def vec():
        return "vector('[" + ",".join(r.choice(odd) if r.random() < share else str(round(r.gauss(0, 1), 3)) for _ in range(dims)) + "]')"
    rows = [f"({i}, {i % 7}, {vec()})" for i in range(1, n + 1)]
    load = [f"CREATE TABLE t(id INTEGER PRIMARY KEY, g INT, e VECTOR({dims}));"]
    load += ["INSERT INTO t VALUES " + ", ".join(rows[i:i + 1000]) + ";" for i in range(0, n, 1000)]
    after = []
    for _ in range(6):
        q = vec()
        after.append(f"SELECT id, vec_distance_{metric}(e, {q}) FROM t {r.choice(['', 'WHERE g = 3 ', 'WHERE id > 50 '])}"
                     f"ORDER BY vec_distance_{metric}(e, {q}) LIMIT 5;")
        after.append(r.choice([f"INSERT INTO t(g, e) VALUES (1, {q});", f"UPDATE t SET e = {q} WHERE id = {r.randint(1, n)};",
                               "DELETE FROM t WHERE id % 50 = 3;"]))
    return load, f"CREATE VECTOR INDEX te ON t(e) METRIC {metric};", after


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    bad = total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        load, index, after = script(random.Random(seed))
        out = []
        for stmts, method in ((load + after, "scalar_f64"), (load + after, ""), (load + [index, "PRAGMA vector_recall = 'exact';"] + after, ""),
                              (load + [index] + after, "")):
            env = {**os.environ, "MINIDB_DISTANCE": method} if method else None
            p = subprocess.run([a.bin, "--json"], input="\n".join(stmts), text=True, capture_output=True, timeout=300, env=env)
            if p.returncode or "ERROR" in p.stderr or "runtime error" in p.stderr:
                print(f"seed {seed}: exit {p.returncode} {p.stderr[-300:]}")
                bad += 1
            out.append([[v[1] for v in json.loads(x).get("rows") or []] for x in p.stdout.splitlines()[-len(after):]])
        hit = asked = 0
        for q, true, want, exact, near in zip(after, *out):
            total += 1
            if not all(x == y or (x is not None and y is not None and abs(x - y) <= 1e-6 * abs(x) + 1e-7 * ("cosine" in q)) for x, y in zip(true, want)):
                print(f"seed {seed}: {q[:200]}\n  in 64 bits {true}\n  as usual {want}")
                bad += 1
                break
            if exact != want:
                print(f"seed {seed}: {q[:200]}\n  with an index {exact}\n  without {want}")
                bad += 1
                break
            asked += len(want)
            hit += sum(1 for d in near if d is None or (want[-1] is not None and d <= want[-1]))
        if hit < 0.8 * asked:  # (the default's target is 0.95 on average)
            print(f"seed {seed}: at the default recall target only {hit} of {asked} nearest rows found")
            bad += 1
    print(f"{total} statements, {bad} problems")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
