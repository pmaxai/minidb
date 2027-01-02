#!/usr/bin/env python3
"""Exact searches of a vector index with the bounds of area list_codes' method centred
(src/ivf_lists.c: what a row's codes miss, split along its list's centroid) timed against
the bounds of method int8, both in ONE process: MINIDB_LIST_CODES=ab makes the lists'
copies as centred does and lets every other search of a thread bound as int8 does, and
MINIDB_VTIME sums the thread CPU time of the two kinds apart (between two processes the
same code differs by 20-40% on some machines, by where its memory lies). The script loads
the bench's vectors (tests/bench.py data: run it once with vec1m first), builds the index
and sends every query twice in a row, so that each is searched both ways; which way comes
first alternates.

    python3 tools/list_codes_ab.py [--bin ./minidb] [--rows 1000000] [--queries 400] [-n 3]
                                   [--parts :,:_f50,:_f10,:_f1] [--statements serial]
                                   [--metric cosine] [--k 10] [--no-index]

A part is TARGET:FILTER (TARGET empty or 1: exact; the searches below recall 1 do not read
these copies) with the bench's filters (_f50 cat < 50, _f10 cat < 10, _f1 cat = 7, _f01
sub = 7) or a condition of its own on cat (0 … 99) and sub (0 … 999). Prints per part the
microseconds per search of each way for each of the -n processes, the medians, int8 /
centred (the median of the processes' ratios), the exact distances a search computed, and
in how many pairs the two ways gave different answers (none: both are exact).
--no-index: the searches walk the clusters of the load (no CREATE VECTOR INDEX; not timed
apart there: the answers are compared with a process of method int8)."""
import argparse, json, os, re, statistics, struct, subprocess, sys, tempfile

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
    ap.add_argument("--parts", default=":,:_f50,:_f10,:_f1")
    ap.add_argument("--statements", default="serial")
    ap.add_argument("--metric", default="cosine")
    ap.add_argument("--k", type=int, default=10)
    ap.add_argument("--no-index", action="store_true")
    a = ap.parse_args()
    base = bench.vectors_file("scale", 1000000, 21, 42)
    qfile = bench.vectors_file("scale_queries_ab", 2000, 22, 42)
    with open(qfile, "rb") as f:
        raw = f.read()
    qs = [struct.unpack_from("<%df" % D, raw, i * 4 * D) for i in range(min(a.queries, len(raw) // (4 * D)))]
    parts = [p.partition(":")[::2] for p in a.parts.split(",")]
    fn = "vec_distance_l2" if a.metric == "l2" else "vec_distance_cosine"
    with tempfile.TemporaryDirectory() as wd:
        path = os.path.join(wd, "ab.sql")
        first = []  # per part: the output line of its first search
        with open(path, "w") as o:
            o.write("CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR(%d));\n" % D)
            o.write("INSERT INTO docs (id, cat, sub, emb) SELECT n, n %% 100, n %% 1000, v FROM read_vectors('%s', %d)%s;\n"
                    % (base, D, "" if a.rows >= 1000000 else " LIMIT %d" % a.rows))
            lines = 2
            if not a.no_index:
                o.write("CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC %s;\n" % a.metric)
                lines += 1
            head = lines
            for target, filt in parts:
                o.write("PRAGMA vector_recall = %s;\n" % (target or "1"))
                first.append(lines + 1)
                for q in qs:
                    line = "SELECT id FROM docs%s ORDER BY %s(emb, '[%s]') LIMIT %d;\n" % (
                        FILTERS.get(filt, " WHERE " + filt), fn, ",".join(repr(round(x, 7)) for x in q), a.k)
                    o.write(line + line)
                lines += 1 + 2 * len(qs)
        res, order, answers, work = {}, [], None, {}
        for _ in range(a.n):
            env = dict(os.environ, MINIDB_VTIME="1", MINIDB_LIST_CODES="ab", MINIDB_STATEMENTS=a.statements)
            p = subprocess.run([a.bin, "--json"], stdin=open(path), env=env, capture_output=True, text=True)
            keep = answers is None
            if keep:
                answers = p.stdout.splitlines()
                if len(answers) != lines:
                    print("%d lines of answers for %d statements" % (len(answers), lines))
                    sys.exit(1)
            for line in p.stderr.splitlines():
                m = re.match(r"vtime list codes (int8|centred) ([\d.]+) sel ([\d.]+): (\d+) searches, ([\d.]+) us each(?:, refined (\d+), exact (\d+))?", line)
                if not m:
                    continue
                key = (m.group(2), m.group(3))
                if key not in order:
                    order.append(key)
                res.setdefault((key, m.group(1)), []).append(float(m.group(5)))
                if keep:
                    work[(key, m.group(1))] = m.group(7)
        for key in order:
            w, wo = res.get((key, "centred"), [0]), res.get((key, "int8"), [0])
            ratio = statistics.median([y / max(x, 1e-9) for x, y in zip(w, wo)])  # (per process: the two share its luck)
            print("target %s, filter keeps %s: centred %s us | int8 %s us | medians %.1f / %.1f, int8 / centred x%.3f"
                  " (exact distances a search: %s | %s)" % (
                      key[0], key[1], " ".join("%.0f" % x for x in w), " ".join("%.0f" % x for x in wo),
                      statistics.median(w), statistics.median(wo), ratio, work.get((key, "centred")), work.get((key, "int8"))))
        rows = lambda at: sorted(r[0] for r in json.loads(answers[at])["rows"])
        plain = None
        if a.no_index:  # (nothing is timed apart without an index: the answers against method int8's)
            env = dict(os.environ, MINIDB_LIST_CODES="int8", MINIDB_STATEMENTS=a.statements)
            plain = subprocess.run([a.bin, "--json"], stdin=open(path), env=env, capture_output=True, text=True).stdout.splitlines()
        for i, (target, filt) in enumerate(parts):
            differ = 0
            for j in range(len(qs)):
                at = first[i] + 2 * j
                differ += rows(at) != rows(at + 1)
                if plain:
                    differ += rows(at) != sorted(r[0] for r in json.loads(plain[at])["rows"])
            print("part %s:%s: %d of %d pairs gave different answers" % (target or "1", filt, differ, len(qs)))
        _ = head


if __name__ == "__main__":
    main()
