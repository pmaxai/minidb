#!/usr/bin/env python3
"""The groups of lists above an ivf index (src/ivf_groups.c, src/ivf_est_groups.c) change
no answer: clustered unit vectors (centres at random, as tests/bench.py makes them; each
cluster in several lists), an index, and the same searches with MINIDB_IVF_GROUPS=0 and
with groups, at recall targets below 1 and at 1, with and without filters. Every answer
must be the same in both runs, and the exact ones those of a scan (method flat). Prints
how many searches went by the index, and with MINIDB_VTIME the products a search made
with groups' centres and with lists.

    python3 tools/probe_groups.py [--bin ./minidb] [--rows 40000] [--dims 64] [--clusters 60]
                                  [--queries 60] [--seed 1] [--metric cosine|l2] [--least 8]
                                  [--far]

--least N: groups for indexes of N lists or more (MINIDB_IVF_GROUPS=N; the default of the
engine is 256 lists, which 40,000 rows do not always reach). --far: half of the queries
are far from every cluster (searches that open every group)."""
import argparse, json, math, os, random, re, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
FILTERS = ["", " WHERE cat < 10", " WHERE cat = 7"]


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
    ap.add_argument("--clusters", type=int, default=60)
    ap.add_argument("--queries", type=int, default=60)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--metric", default="cosine")
    ap.add_argument("--least", type=int, default=8)
    ap.add_argument("--far", action="store_true")
    a = ap.parse_args()
    r = random.Random(a.seed)
    cent = [[r.gauss(0, 1) for _ in range(a.dims)] for _ in range(a.clusters)]
    rows = vectors(r, a.rows, a.dims, cent, 0.45)
    queries = vectors(r, a.queries, a.dims, cent, 0.45)
    if a.far:
        for i in range(0, a.queries, 2):
            v = [r.gauss(0, 1) for _ in range(a.dims)]
            norm = math.sqrt(sum(x * x for x in v))
            queries[i] = [x / norm for x in v]
    fn = "vec_distance_cosine" if a.metric == "cosine" else "vec_distance_l2"
    with tempfile.TemporaryDirectory() as wd:
        path = os.path.join(wd, "groups.sql")
        kinds = []
        with open(path, "w") as f:
            f.write("CREATE TABLE docs (id INTEGER PRIMARY KEY, cat INTEGER, emb VECTOR(%d));\n" % a.dims)
            for at in range(0, a.rows, 500):
                f.write("INSERT INTO docs VALUES " + ",".join("(%d,%d,%s)" % (i + 1, i % 100, lit(rows[i]))
                                                               for i in range(at, min(a.rows, at + 500))) + ";\n")
            f.write("CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC %s;\n" % a.metric)
            for target in ("0.95", "0.99", "1"):
                f.write("PRAGMA vector_recall = %s;\n" % target)
                for where in FILTERS:
                    for q in queries:
                        sel = "SELECT id FROM docs%s ORDER BY %s(emb, %s) LIMIT 10;\n" % (where, fn, lit(q))
                        f.write(sel + "EXPLAIN QUERY PLAN " + sel)
                        kinds.append((target, where))
            # rows that came later are found as well (the groups' radii and bounds follow)
            more = vectors(r, 600, a.dims, cent, 0.45)
            f.write("INSERT INTO docs VALUES " + ",".join("(%d,%d,%s)" % (a.rows + i + 1, i % 100, lit(more[i]))
                                                           for i in range(600)) + ";\n")
            for target in ("0.95", "1"):
                f.write("PRAGMA vector_recall = %s;\n" % target)
                for q in more[:a.queries]:
                    sel = "SELECT id FROM docs ORDER BY %s(emb, %s) LIMIT 10;\n" % (fn, lit(q))
                    f.write(sel + "EXPLAIN QUERY PLAN " + sel)
                    kinds.append((target + " after INSERT", ""))
        answers, bad = {}, False
        for name, env in (("flat", {"MINIDB_VECTOR_INDEX": "flat"}), ("without", {"MINIDB_IVF_GROUPS": "0"}),
                          ("with", {"MINIDB_IVF_GROUPS": str(a.least)})):
            e = dict(os.environ, MINIDB_VTIME="1", **env)
            p = subprocess.run([a.bin, "--json"], stdin=open(path), env=e, capture_output=True, text=True)
            lines = [json.loads(x) for x in p.stdout.splitlines()]
            if any(not x.get("ok") for x in lines):
                print("%-8s an error: %s" % (name, [x for x in lines if not x.get("ok")][0]))
                sys.exit(1)
            got = [x["rows"] for x in lines if x.get("columns") == ["id"]]
            plans = [json.dumps(x.get("rows")) for x in lines if x.get("columns") != ["id"] and "rows" in x]
            answers[name] = got
            if name == "flat":
                continue
            by = sum("USING VECTOR INDEX" in plan for plan in plans)
            prods = [m.groups() for m in re.finditer(r"groups (\d+), their lists scored ([\d.]+)", p.stderr)]
            print("%-8s groups: %d of %d searches by the index%s" % (
                name, by, len(got), "; products per search with groups' centres / with lists: " +
                ", ".join("%s / %s" % x for x in prods) if prods else ""))
            if name == "with" and not prods:
                print("with     groups: none were made (fewer lists than --least, or the lists are no clusters)")
        for i, (target, where) in enumerate(kinds):
            if answers["with"][i] != answers["without"][i]:
                bad = True
                print("differs with groups: target %s%s, query %d" % (target, where, i))
            if target.startswith("1") and answers["with"][i] != answers["flat"][i]:
                bad = True
                print("differs from the scan: target %s%s, query %d" % (target, where, i))
        print("%d searches: the same answers with and without groups, the exact ones as the scan's" % len(kinds)
              if not bad else "FAILED")
        sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
