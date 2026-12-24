#!/usr/bin/env python3
"""A query's planes (src/ivf_bits.c bits_query) made with AVX2 against one dimension at a
time (MINIDB_IVF_QPLANES=plain): the same searches in processes of both kinds in turn,
their thread CPU time per search (MINIDB_VTIME), and whether both printed the same
answers. The planes are made once per search, whatever the index's size, so small
indexes show the difference best. Uses the bench's vectors (tests/bench.py data: run it
once with the vector benchmarks first).

    python3 tools/qplanes_ab.py [--bin ./minidb] [--rows 60000] [--queries 400] [-n 8]
                                [--parts 0.95:,0.99:,0.95:_f50]

A part is TARGET:FILTER with the bench's filters (_f50 cat < 50, _f10 cat < 10). Prints per
part the microseconds per search of each process, the medians and plain / AVX2."""
import argparse, hashlib, os, re, statistics, struct, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (vectors_file: the bench's data files)

FILTERS = {"": "", "_f50": " WHERE cat < 50", "_f10": " WHERE cat < 10"}
D = 384


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rows", type=int, default=60000)
    ap.add_argument("--queries", type=int, default=400)
    ap.add_argument("-n", type=int, default=8)
    ap.add_argument("--parts", default="0.95:,0.99:,0.95:_f50")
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
                    o.write("SELECT id FROM docs%s ORDER BY vec_distance_cosine(emb, '[%s]') LIMIT 10;\n" % (
                        FILTERS[filt], ",".join(repr(round(x, 7)) for x in q)))
        res, order, sums = {}, [], {}
        for i in range(a.n):
            for way in (("plain", "avx2") if i % 2 == 0 else ("avx2", "plain")):
                env = dict(os.environ, MINIDB_VTIME="1", MINIDB_STATEMENTS="serial")
                env.pop("MINIDB_IVF_QPLANES", None)
                if way == "plain":
                    env["MINIDB_IVF_QPLANES"] = "plain"
                p = subprocess.run([a.bin, "--json"], stdin=open(path), env=env, capture_output=True, text=True)
                sums.setdefault(way, set()).add(hashlib.md5(p.stdout.encode()).hexdigest())
                for line in p.stderr.splitlines():
                    m = re.match(r"vtime \S+ ([\d.]+) sel ([\d.]+): (\d+) searches, ([\d.]+) us each", line)
                    if not m:
                        continue
                    key = (m.group(1), m.group(2))
                    if key not in order:
                        order.append(key)
                    res.setdefault((key, way), []).append(float(m.group(4)))
        for key in order:
            w, wo = res[(key, "avx2")], res[(key, "plain")]
            print("target %s, filter keeps %s: AVX2 %s us | plain %s us | medians %.1f / %.1f, plain / AVX2 x%.3f" % (
                key[0], key[1], " ".join("%.0f" % x for x in w), " ".join("%.0f" % x for x in wo),
                statistics.median(w), statistics.median(wo), statistics.median(wo) / max(statistics.median(w), 1e-9)))
        same = len(sums["plain"]) == 1 and sums["plain"] == sums["avx2"]
        print("answers: %s" % ("the same in all processes" if same else "NOT the same in all processes"))


if __name__ == "__main__":
    main()
