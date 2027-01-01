#!/usr/bin/env python3
"""The two methods of area vector_parse (src/vecblocks.c: a vector's text read four numbers
at a time, `blocks`, or one by one, `numbers`) timed against each other.

1. Statements that do nothing but read a vector of 384 numbers as the benchmarks write them
   (`SELECT vec_dims(vector('[…]'))` would print the text as the column's name, so it is
   `SELECT vec_dims(v) FROM (SELECT vector('[…]') AS v)`): a file of them through a process
   of each method in turn, -n times; processor and wall time per statement.
2. Searches (tests/bench.py's data: run it once with vec1m first): two processes side by
   side, one of each method, with the same table of --rows vectors and its index; the same
   block of 50 searches is sent to them in turn, --blocks times; the median of a block's
   time per search, the median difference of the pairs, and the processor time of each
   process per search. (Between runs this machine differs by a third: only pairs count.)

    python3 tools/vector_parse_ab.py [--bin ./minidb] [-n 5] [--rows 200000] [--blocks 201]
                                     [--parts "r95;r95 sub = 7;exact cat < 10"] [--no-searches]"""
import argparse, os, statistics, subprocess, sys, tempfile, time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402

PARTS = {"r95": (0.95, ""), "r95 cat < 50": (0.95, " WHERE cat < 50"), "r95 cat = 7": (0.95, " WHERE cat = 7"),
         "r95 sub = 7": (0.95, " WHERE sub = 7"), "r99": (0.99, ""), "exact": (1, ""), "exact cat < 10": (1, " WHERE cat < 10")}
METHODS = ("numbers", "blocks")


def cpu_of(pid):
    f = open("/proc/%d/stat" % pid).read().split()
    return (int(f[13]) + int(f[14])) / os.sysconf("SC_CLK_TCK")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("-n", type=int, default=5)
    ap.add_argument("--rows", type=int, default=200000)
    ap.add_argument("--blocks", type=int, default=201)
    ap.add_argument("--parts", default="r95;r95 sub = 7;exact cat < 10")
    ap.add_argument("--no-searches", action="store_true")
    a = ap.parse_args()
    qs = bench.read_vectors(bench.vectors_file("scale_queries", 200, 22, 42))
    with tempfile.TemporaryDirectory() as wd:
        path = os.path.join(wd, "lit.sql")
        count = 0
        with open(path, "w") as f:
            for _ in range(100):
                for q in qs:
                    f.write("SELECT vec_dims(v) FROM (SELECT %s AS v);\n" % bench.vec_literal(q))
                    count += 1
        res = {m: [] for m in METHODS}
        for i in range(a.n):
            for m in METHODS if i % 2 == 0 else METHODS[::-1]:
                t0 = time.time()
                p = subprocess.Popen([a.bin, "--json"], stdin=open(path), stdout=subprocess.DEVNULL, env=dict(os.environ, MINIDB_VECTOR_PARSE=m))
                _, _, ru = os.wait4(p.pid, 0)
                res[m].append(((ru.ru_utime + ru.ru_stime) / count * 1e6, (time.time() - t0) / count * 1e6))
        for m in METHODS:
            print("%-8s a statement that reads a vector of 384 numbers: processor %.1f us, wall %.1f us (medians of %d)" % (
                m, statistics.median(x[0] for x in res[m]), statistics.median(x[1] for x in res[m]), a.n))
        if a.no_searches:
            return
        base = bench.vectors_file("scale", 1000000, 21, 42)
        engines = []
        for m in METHODS:
            d = tempfile.mkdtemp(dir=wd)
            e = bench.Engine(a.bin, os.path.join(d, "a.db"), dict(os.environ, MINIDB_VECTOR_PARSE=m), d)
            e.run(["CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR(384));",
                   "INSERT INTO docs (id, cat, sub, emb) SELECT n, n %% 100, n %% 1000, v FROM read_vectors('%s', 384) LIMIT %d;" % (base, a.rows),
                   "CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;"], 600)
            engines.append(e)
        for name in a.parts.split(";"):
            target, where = PARTS[name]
            stmts = ["SELECT id FROM docs%s ORDER BY vec_distance_cosine(emb, %s) LIMIT 10;" % (where, bench.vec_literal(v)) for v in qs[:50]]
            ts = [[], []]
            for e in engines:
                e.run(["PRAGMA vector_recall = %s;" % target], 60)
                e.run(stmts, 60)
            c0 = [cpu_of(e.p.pid) for e in engines]
            for b in range(a.blocks):
                for i in (0, 1) if b % 2 == 0 else (1, 0):
                    ts[i].append(engines[i].run(stmts, 60)[0])
            c1 = [cpu_of(e.p.pid) for e in engines]
            med = [statistics.median(t) / 50 * 1e6 for t in ts]
            diffs = [(x - y) / 50 * 1e6 for x, y in zip(ts[0], ts[1])]
            print("%-16s numbers %.1f us a search, blocks %.1f us (x%.3f); numbers - blocks by pairs: median %+.1f us; processor a search %.1f / %.1f us" % (
                name, med[0], med[1], med[0] / med[1], statistics.median(diffs), (c1[0] - c0[0]) / (a.blocks * 50) * 1e6, (c1[1] - c0[1]) / (a.blocks * 50) * 1e6),
                flush=True)
        for e in engines:
            e.close()


if __name__ == "__main__":
    main()
