#!/usr/bin/env python3
"""Per-query latency and recall of indexed vector search at each recall
target and filter, on a database file kept between runs (stage 11 work).

usage: tools/vec_recall.py [--bin ./minidb] [--n 1000000] [--queries 50]
                           [--db /tmp/vec_recall_N.db] [--rebuild]
                           [--targets 0.95,0.99,1] [--env K=V ...]
                           [--base F --qfile Q]  (other data: n x 384 f32)
                           [--method ivf_est] [--k 10]

The data comes from tests/bench.py's generator files in
/tmp/minidb-bench-data (scale_<N>x384_s42_21.f32 and the query file;
run `python3 tests/bench.py --only vec1m_scan` once to make them). The
table is docs (id, cat = id % 100, sub = id % 1000, emb VECTOR(384)) with
CREATE VECTOR INDEX docs_emb ... METRIC cosine, as in bench.py. Truth is
minidb's own exact answer (the same query without the vector pushdown:
max(distance, 0)). Timings: median and mean milliseconds per statement, one
statement at a time through a pipe (the first query of each kind after
opening is reported apart). "read" is the share of the rows whose bound
or distance was looked at (100: a scan).
"""
import argparse
import json
import os
import re
import struct
import subprocess
import sys
import time

DIMS = 384
DATA = "/tmp/minidb-bench-data"
FILTERS = [("", ""), ("f10", " WHERE cat < 10"), ("f1", " WHERE cat = 7"), ("f01", " WHERE sub = 7")]


def vec_lit(q):
    return "'[" + ",".join("%.6g" % x for x in q) + "]'"


class Engine:
    def __init__(self, binary, db, env):
        e = dict(os.environ)
        e.update(env)
        self.p = subprocess.Popen([binary, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  bufsize=0, env=e)

    def run(self, sql):
        t = time.perf_counter()
        self.p.stdin.write((sql + "\n").encode())
        line = self.p.stdout.readline()
        return time.perf_counter() - t, json.loads(line)

    def close(self):
        self.p.stdin.close()
        self.p.wait()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=1_000_000)
    ap.add_argument("--queries", type=int, default=50)
    ap.add_argument("--db")
    ap.add_argument("--rebuild", action="store_true")
    ap.add_argument("--targets", default="0.95,0.99,1")
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--base", help="other vectors (f32 file of n x 384), e.g. unclustered random ones")
    ap.add_argument("--qfile", help="other queries (f32 file)")
    ap.add_argument("--method", default="", help="CREATE VECTOR INDEX ... USING this method")
    ap.add_argument("--k", type=int, default=10)
    a = ap.parse_args()
    base = a.base or os.path.join(DATA, f"scale_{a.n}x{DIMS}_s42_21.f32")
    qfile = a.qfile or os.path.join(DATA, f"scale_queries_200x{DIMS}_s42_22.f32")
    if not os.path.exists(base) or not os.path.exists(qfile):
        sys.exit(f"missing {base} or {qfile}: run tests/bench.py (vec1m group, --quick for 100k) once")
    db = a.db or f"/tmp/vec_recall_{a.n}{a.method and '_' + a.method}.db"
    env = dict(kv.split("=", 1) for kv in a.env)
    if a.rebuild or not os.path.exists(db):
        for f in os.listdir(os.path.dirname(db)):
            if f.startswith(os.path.basename(db)):
                os.remove(os.path.join(os.path.dirname(db), f))
        e = Engine(a.bin, db, env)
        for sql in [f"CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR({DIMS}));",
                    f"INSERT INTO docs (id, cat, sub, emb) SELECT n, n % 100, n % 1000, v FROM read_vectors('{base}', {DIMS});",
                    f"CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine{a.method and ' USING ' + a.method};"]:
            secs, r = e.run(sql)
            print(f"  setup {secs:7.2f} s  {sql[:60]}", flush=True)
            if not r.get("ok"):
                sys.exit(f"setup failed: {r}")
        e.close()
    raw = open(qfile, "rb").read()
    qs = [struct.unpack_from(f"<{DIMS}f", raw, i * DIMS * 4) for i in range(a.queries)]
    e = Engine(a.bin, db, env)
    secs, cnt = e.run("SELECT count(*) FROM docs;")
    rows = cnt["rows"][0][0]
    print(f"  open + count {secs * 1e3:8.1f} ms", flush=True)
    truth = {}
    for fname, where in FILTERS:
        truth[fname] = []
        for q in qs:
            _, r = e.run(f"SELECT id FROM docs{where} ORDER BY max(vec_distance_cosine(emb, {vec_lit(q)}), 0) LIMIT {a.k};")
            truth[fname].append({row[0] for row in r["rows"]})
    print(f"{'target':>7} {'filter':>6} {'first ms':>9} {'median ms':>10} {'mean ms':>8} {'recall':>7} {'read %':>7}  plan")
    for t in a.targets.split(","):
        e.run(f"PRAGMA vector_recall = {t};")
        for fname, where in FILTERS:
            times, rec, plan, read = [], [], "", []
            for i, q in enumerate(qs):
                sql = f"SELECT id FROM docs{where} ORDER BY vec_distance_cosine(emb, {vec_lit(q)}) LIMIT {a.k};"
                secs, r = e.run(sql)
                times.append(secs)
                got = {row[0] for row in r.get("rows", [])}
                want = truth[fname][i]
                rec.append(len(got & want) / len(want) if want else 1.0)
                _, x = e.run("EXPLAIN QUERY PLAN " + sql)
                line = x["rows"][0][3] if x.get("rows") else ""
                plan = plan or line
                m = re.search(r"(\d+) rows\)", line)
                read.append(100.0 * int(m.group(1)) / rows if m and " not used" not in line else 100.0)
            rest = sorted(times[1:]) or times
            print(f"{t:>7} {fname or '-':>6} {times[0] * 1e3:9.2f} {rest[len(rest) // 2] * 1e3:10.3f} "
                  f"{sum(rest) / len(rest) * 1e3:8.3f} {sum(rec) / len(rec):7.4f} {sum(read) / len(read):7.2f}  {plan[60:230]}", flush=True)
    e.close()


if __name__ == "__main__":
    main()
