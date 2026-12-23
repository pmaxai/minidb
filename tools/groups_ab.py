#!/usr/bin/env python3
"""The groups of lists above an ivf index (src/ivf_groups.c, src/ivf_est_groups.c) timed
against the same searches without them, both in ONE process: MINIDB_IVF_GROUPS=ab lets
every other search of a thread go without the groups, and MINIDB_VTIME sums the thread CPU
time of the two kinds apart (between two processes the same code differs by 20-40% on
some machines, by where its memory lies). The script loads the bench's vectors
(tests/bench.py data: run it once with vec1m or the vector benchmarks first), builds the
index and sends every query twice in a row, so that each is searched both ways; which way
comes first alternates.

    python3 tools/groups_ab.py [--bin ./minidb] [--rows 1000000] [--queries 400] [-n 3]
                               [--parts 0.95:,0.99:,1:,0.95:_f10,1:_f10,1:_f1]
                               [--statements serial]

A part is TARGET:FILTER with the bench's filters (_f50 cat < 50, _f10 cat < 10, _f1
cat = 7, _f01 sub = 7). Prints per part the microseconds per search with and without
groups for each of the -n processes, the medians, and without / with.
Queries: 2000 from the bench's generator (its seed and stream, so the first 200 are the
bench's own)."""
import argparse, os, re, statistics, struct, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (vectors_file: the bench's data files)

FILTERS = {"": "", "_f50": " WHERE cat < 50", "_f10": " WHERE cat < 10", "_f1": " WHERE cat = 7", "_f01": " WHERE sub = 7"}
D = 384


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rows", type=int, default=1000000)
    ap.add_argument("--queries", type=int, default=400)
    ap.add_argument("-n", type=int, default=3)
    ap.add_argument("--parts", default="0.95:,0.99:,1:,0.95:_f10,1:_f10,1:_f1")
    ap.add_argument("--statements", default="serial")
    a = ap.parse_args()
    base = bench.vectors_file("scale", 1000000, 21, 42)
    qfile = bench.vectors_file("scale_queries_ab", 2000, 22, 42)
    with open(qfile, "rb") as f:
        raw = f.read()
    qs = [struct.unpack_from("<%df" % D, raw, i * 4 * D) for i in range(min(a.queries, len(raw) // (4 * D)))]
    with tempfile.TemporaryDirectory() as wd:
        path = os.path.join(wd, "ab.sql")
        with open(path, "w") as o:
            o.write("CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR(%d));\n" % D)
            o.write("INSERT INTO docs (id, cat, sub, emb) SELECT n, n %% 100, n %% 1000, v FROM read_vectors('%s', %d)%s;\n"
                    % (base, D, "" if a.rows >= 1000000 else " LIMIT %d" % a.rows))
            o.write("CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;\n")
            for part in a.parts.split(","):
                target, _, filt = part.partition(":")
                o.write("PRAGMA vector_recall = %s;\n" % target)
                for q in qs:
                    line = "SELECT id FROM docs%s ORDER BY vec_distance_cosine(emb, '[%s]') LIMIT 10;\n" % (
                        FILTERS[filt], ",".join(repr(round(x, 7)) for x in q))
                    o.write(line + line)
        res, order, extra = {}, [], {}
        for _ in range(a.n):
            env = dict(os.environ, MINIDB_VTIME="1", MINIDB_IVF_GROUPS="ab", MINIDB_STATEMENTS=a.statements)
            p = subprocess.run([a.bin, "--json"], stdin=open(path), env=env, capture_output=True, text=True)
            for line in p.stderr.splitlines():
                m = re.match(r"vtime (with|without) groups ([\d.]+) sel ([\d.]+): (\d+) searches, ([\d.]+) us each(.*)", line)
                if not m:
                    continue
                key = (m.group(2), m.group(3))
                if key not in order:
                    order.append(key)
                res.setdefault((key, m.group(1)), []).append(float(m.group(5)))
                if m.group(1) == "with":
                    extra[key] = re.sub(r", refined \d+, exact \d+", "", m.group(6)).lstrip(", ")
        if not order:
            print("no searches were timed: does the index have groups? (2000 lists at 1M rows; none for data without clusters)")
            sys.exit(1)
        for key in order:
            w, wo = res.get((key, "with"), [0]), res.get((key, "without"), [0])
            print("target %s, filter keeps %s: with groups %s us | without %s us | medians %.1f / %.1f, without / with x%.3f (%s)" % (
                key[0], key[1], " ".join("%.0f" % x for x in w), " ".join("%.0f" % x for x in wo),
                statistics.median(w), statistics.median(wo), statistics.median(wo) / max(statistics.median(w), 1e-9),
                extra.get(key, "")))


if __name__ == "__main__":
    main()
