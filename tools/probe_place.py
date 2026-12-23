#!/usr/bin/env python3
"""How rows are placed into the lists of an ivf index without AMX tiles (ivf.c assign_run):
clustered unit vectors (centres at random, as tests/bench.py makes them), an index, exact
searches with EXPLAIN QUERY PLAN, once with MINIDB_IVF_PLACE=fast (the nearest centroid of the
3 nearest coarse groups, whatever its distance) and once with the default (rows unusually far
from the centroid found are tried against all). Prints the lists and rows an exact search
reads on average, and checks that both give the answers of an exact scan (method flat).
On a processor with AMX tiles rows are placed against every centroid anyway: the script then
sets MINIDB_IVF_NO_AMX=1 for both runs.

    python3 tools/probe_place.py [--bin ./minidb] [--rows 40000] [--dims 64] [--clusters 120]
                                 [--queries 100] [--seed 1] [--metric cosine|l2]"""
import argparse, json, math, os, random, re, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def vectors(r, n, dims, cent, noise):
    out = []
    for _ in range(n):
        c = cent[r.randrange(len(cent))]
        v = [x + noise * r.gauss(0, 1) for x in c]
        norm = math.sqrt(sum(x * x for x in v))
        out.append([x / norm for x in v])
    return out


def lit(v):
    return "'[" + ",".join("%.6f" % x for x in v) + "]'"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rows", type=int, default=40000)
    ap.add_argument("--dims", type=int, default=64)
    ap.add_argument("--clusters", type=int, default=120)
    ap.add_argument("--queries", type=int, default=100)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--metric", default="cosine")
    a = ap.parse_args()
    r = random.Random(a.seed)
    cent = [[r.gauss(0, 1) for _ in range(a.dims)] for _ in range(a.clusters)]
    rows = vectors(r, a.rows, a.dims, cent, 0.45)
    queries = vectors(r, a.queries, a.dims, cent, 0.45)
    fn = "vec_distance_cosine" if a.metric == "cosine" else "vec_distance_l2"
    with tempfile.TemporaryDirectory() as wd:
        path = os.path.join(wd, "place.sql")
        with open(path, "w") as f:
            f.write("CREATE TABLE docs (id INTEGER PRIMARY KEY, emb VECTOR(%d));\n" % a.dims)
            for at in range(0, a.rows, 500):
                f.write("INSERT INTO docs VALUES " + ",".join("(%d,%s)" % (i + 1, lit(rows[i]))
                                                               for i in range(at, min(a.rows, at + 500))) + ";\n")
            f.write("CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC %s;\n" % a.metric)
            f.write("PRAGMA vector_recall = 1;\n")
            for q in queries:
                sel = "SELECT id FROM docs ORDER BY %s(emb, %s) LIMIT 10;\n" % (fn, lit(q))
                f.write(sel + "EXPLAIN QUERY PLAN " + sel)
        answers, bad = {}, False
        for name, env in (("flat", {"MINIDB_VECTOR_INDEX": "flat"}), ("fast", {"MINIDB_IVF_PLACE": "fast"}), ("checked", {})):
            e = dict(os.environ, MINIDB_IVF_NO_AMX="1", **env)
            p = subprocess.run([a.bin, "--json"], stdin=open(path), env=e, capture_output=True, text=True)
            lines = [json.loads(x) for x in p.stdout.splitlines()]
            got = [x["rows"] for x in lines if x.get("columns") == ["id"]]
            plans = [json.dumps(x.get("rows")) for x in lines if x.get("columns") != ["id"] and "rows" in x]
            answers[name] = got
            if name == "flat":
                continue
            lists, tested, n = 0, 0, 0
            for plan in plans:
                m = re.search(r"exact search: (\d+) of (\d+) lists, (\d+) rows", plan)
                if m:
                    lists += int(m.group(1)); tested += int(m.group(3)); n += 1
                    total = int(m.group(2))
            if n:
                print("%-8s %d of %d searches by the index: %.1f of %d lists, %.0f rows read each"
                      % (name, n, len(got), lists / n, total, tested / n))
            else:
                print("%-8s no search by the index" % name)
            if got != answers["flat"]:
                bad = True
                print("%-8s answers differ from the exact scan's" % name)
        print("answers as the exact scan's" if not bad else "FAILED")
        sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
