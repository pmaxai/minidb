#!/usr/bin/env python3
"""Exact vector searches with the bounds of area list_codes' method centred
(src/ivf_lists.c) must give what the executor gives without any bound: every query
`… ORDER BY vec_distance_*(emb, q), id LIMIT k` is sent again with the distance written
`(… + 0)`, which no search recognises (every row's distance is computed and sorted), and
the two answers are compared (ids and distances as printed).

Each round loads one table of clustered vectors from a file (--rows or more, so that the
load makes the int8 copy and the clusters: 16384 at least), with or without a vector index
(recall target 1), cosine or l2 (whose lists method centred leaves as they are). Rows lie
around a few centres, as near as --spread says or (every third round) much nearer or
farther; some are copies of others (ties), and the queries are rows with a little noise, a
centre, a point between two centres, or anything; with and without a filter, k from 1 to
60. The engine runs with MINIDB_LIST_CODES=centred (--method to try another).

usage: tools/probe_list_codes.py [--bin ./minidb] [--rounds 4] [--seed 1] [--rows 17000]
                                 [--queries 40] [--method centred]
Exit 1 if any answer differs. Last line: "N queries, M differ"."""
import argparse
import json
import os
import random
import struct
import subprocess
import sys
import tempfile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rows", type=int, default=17000)
    ap.add_argument("--queries", type=int, default=40)
    ap.add_argument("--method", default="centred")
    a = ap.parse_args()
    rng = random.Random(a.seed)
    env = dict(os.environ, MINIDB_LIST_CODES=a.method)
    total = bad = 0
    with tempfile.TemporaryDirectory() as wd:
        for rnd in range(a.rounds):
            d = rng.choice([8, 24, 33, 64])
            n = rng.randint(a.rows, a.rows * 5 // 4)
            l2 = rng.random() < 0.25
            index = rng.random() < 0.5
            spread = [0.45, 0.45, rng.choice([0.02, 0.1, 1.5, 4.0])][rnd % 3]
            centres = [[rng.gauss(0, 1) for _ in range(d)] for _ in range(rng.randint(3, 40))]
            if rng.random() < 0.3:  # (a part that all rows share, as the embeddings of a model do)
                common = [rng.gauss(0, 3) for _ in range(d)]
                centres = [[x + y for x, y in zip(c, common)] for c in centres]
            rows = []
            for i in range(n):
                if rows and rng.random() < 0.01:
                    rows.append(rows[rng.randrange(len(rows))])
                    continue
                c = rng.choice(centres)
                scale = 1.0 if not l2 and rng.random() < 0.5 else rng.choice([0.01, 1.0, 30.0])
                rows.append([(x + spread * rng.gauss(0, 1)) * scale for x in c])
            path = os.path.join(wd, "rows%d.f32" % rnd)
            with open(path, "wb") as f:
                for r in rows:
                    f.write(struct.pack("<%df" % d, *r))
            metric, fn = ("l2", "vec_distance_l2") if l2 else ("cosine", "vec_distance_cosine")
            stmts = ["CREATE TABLE docs (id INTEGER, cat INTEGER, emb VECTOR(%d));" % d,
                     "INSERT INTO docs (id, cat, emb) SELECT n, n %% 10, v FROM read_vectors('%s', %d);" % (path, d)]
            if index:
                stmts += ["CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC %s;" % metric, "PRAGMA vector_recall = 1;"]
            head = len(stmts)
            for _ in range(a.queries):
                kind = rng.randrange(5)
                if kind == 0:
                    q = [x + 0.05 * spread * rng.gauss(0, 1) for x in rng.choice(rows)]
                elif kind == 1:
                    q = list(rng.choice(centres))
                elif kind == 2:
                    c1, c2 = rng.choice(centres), rng.choice(centres)
                    q = [(x + y) / 2 + 0.3 * spread * rng.gauss(0, 1) for x, y in zip(c1, c2)]
                elif kind == 3:
                    q = [x + spread * rng.gauss(0, 1) for x in rng.choice(centres)]
                else:
                    q = [rng.gauss(0, 1) for _ in range(d)]
                where = rng.choice(["", "", " WHERE cat < 5", " WHERE cat = 3", " WHERE cat <> 7", " WHERE id %% 50 = 1"])
                k = rng.choice([1, 3, 10, 10, 60])
                lit = "'[" + ",".join("%.9g" % x for x in q) + "]'"
                for dist in ("%s(emb, %s)" % (fn, lit), "(%s(emb, %s) + 0)" % (fn, lit)):
                    stmts.append("SELECT id, %s AS dist FROM docs%s ORDER BY dist, id LIMIT %d;" % (dist, where.replace("%%", "%"), k))
            p = subprocess.run([a.bin, "--json"], input="\n".join(stmts) + "\n", env=env, capture_output=True, text=True)
            out = p.stdout.splitlines()
            if p.returncode != 0 or len(out) != len(stmts):
                print("round %d: exit code %d, %d answers for %d statements: %s" % (rnd, p.returncode, len(out), len(stmts), p.stderr[-300:]))
                bad += 1
                continue
            for i in range(head, len(stmts), 2):
                total += 1
                one, two = json.loads(out[i]), json.loads(out[i + 1])
                if one.get("ok") is not True or one.get("rows") != two.get("rows"):
                    bad += 1
                    if bad <= 5:
                        print("round %d (%d rows of %d, %s, %s, spread %s): differs: %s" % (
                            rnd, n, d, metric, "index" if index else "no index", spread, stmts[i][:60] + " … " + stmts[i][-60:]))
                        print("  search:   %s" % str(one.get("rows", one))[:300])
                        print("  executor: %s" % str(two.get("rows", two))[:300])
    print("%d queries, %d differ" % (total, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
