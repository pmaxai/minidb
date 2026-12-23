#!/usr/bin/env python3
"""The scan of an ivf index's first codes by tables (src/ivf_bits.h bits_scan_cols) timed
against the scan by planes (bits_scan), both in ONE process: MINIDB_IVF_SCAN=ab lets every
other search of a thread scan by planes, and MINIDB_VTIME sums the thread CPU time of the
two kinds apart (between two processes the same code differs by 20-40% on some machines,
by where its memory lies). The script loads the bench's vectors (tests/bench.py data: run
it once with vec1m or the vector benchmarks first), builds the index and sends every query
twice in a row, so that each is searched both ways; which way comes first alternates.

    python3 tools/scan_ab.py [--bin ./minidb] [--rows 1000000] [--queries 400] [-n 3]
                             [--parts 0.95:,0.99:,0.95:_f50,0.95:_f10] [--recall]
                             [--statements serial]

A part is TARGET:FILTER with the bench's filters (_f50 cat < 50, _f10 cat < 10, _f1
cat = 7, _f01 sub = 7) or a condition of its own on cat (0 … 99) and sub (0 … 999), as in
"0.95:cat < 20". Prints per part the microseconds per search by tables and by
planes for each of the -n processes, the medians, planes / tables (the median of the
processes' ratios), how many rows a search
read the second codes and the vector of, and in how many of the pairs the two ways gave
different answers (each way searches with the slack ivf_rank measured with it). --recall: also the share of the exact searches'
rows (the same queries with vector_recall 1) that each way found.
Queries: 2000 from the bench's generator (its seed and stream, so the first 200 are the
bench's own)."""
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
    ap.add_argument("--parts", default="0.95:,0.99:,0.95:_f50,0.95:_f10")
    ap.add_argument("--recall", action="store_true")
    ap.add_argument("--statements", default="serial")
    a = ap.parse_args()
    base = bench.vectors_file("scale", 1000000, 21, 42)
    qfile = bench.vectors_file("scale_queries_ab", 2000, 22, 42)
    with open(qfile, "rb") as f:
        raw = f.read()
    qs = [struct.unpack_from("<%df" % D, raw, i * 4 * D) for i in range(min(a.queries, len(raw) // (4 * D)))]
    parts = [p.partition(":")[::2] for p in a.parts.split(",")]
    with tempfile.TemporaryDirectory() as wd:
        path = os.path.join(wd, "ab.sql")
        lines = 0
        first = []  # per part: the output line of its first search
        exact = []  # … and of its first exact search (--recall)
        with open(path, "w") as o:
            o.write("CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR(%d));\n" % D)
            o.write("INSERT INTO docs (id, cat, sub, emb) SELECT n, n %% 100, n %% 1000, v FROM read_vectors('%s', %d)%s;\n"
                    % (base, D, "" if a.rows >= 1000000 else " LIMIT %d" % a.rows))
            o.write("CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;\n")
            lines = 3
            for target, filt in parts:
                for t, where in ((target, first), ("1", exact)):
                    if where is exact and not a.recall:
                        continue
                    o.write("PRAGMA vector_recall = %s;\n" % t)
                    where.append(lines + 1)
                    for q in qs:
                        line = "SELECT id FROM docs%s ORDER BY vec_distance_cosine(emb, '[%s]') LIMIT 10;\n" % (
                            FILTERS.get(filt, " WHERE " + filt), ",".join(repr(round(x, 7)) for x in q))
                        o.write(line + line)  # (the exact ones twice too: the pairs stay pairs)
                    lines += 1 + 2 * len(qs)
        res, order, answers, timed, work = {}, [], None, 0, {}
        for _ in range(a.n):
            env = dict(os.environ, MINIDB_VTIME="1", MINIDB_IVF_SCAN="ab", MINIDB_STATEMENTS=a.statements)
            p = subprocess.run([a.bin, "--json"], stdin=open(path), env=env, capture_output=True, text=True)
            keep = answers is None
            if keep:
                answers = p.stdout.splitlines()
                if len(answers) != lines:
                    print("%d lines of answers for %d statements" % (len(answers), lines))
                    sys.exit(1)
            for line in p.stderr.splitlines():
                m = re.match(r"vtime scan by (tables|planes) ([\d.]+) sel ([\d.]+): (\d+) searches, ([\d.]+) us each(?:, refined (\d+), exact (\d+))?", line)
                if not m:
                    continue
                key = (m.group(2), m.group(3))
                if key not in order:
                    order.append(key)
                res.setdefault((key, m.group(1)), []).append(float(m.group(5)))
                timed += int(m.group(4)) if keep else 0
                if keep:
                    work[(key, m.group(1))] = "%s / %s" % (m.group(6), m.group(7))
        if not order:
            print("no searches were timed: does the index have codes, and this processor the kernel (AVX2 at least)?")
            sys.exit(1)
        asked = [t for t, _ in parts]
        for key in order:
            if float(key[0]) == 1 and "1" not in asked:
                continue  # (the exact searches of --recall: they scan no codes)
            w, wo = res.get((key, "tables"), [0]), res.get((key, "planes"), [0])
            ratio = statistics.median([y / max(x, 1e-9) for x, y in zip(w, wo)])  # (per process: the two share its luck)
            print("target %s, filter keeps %s: by tables %s us | by planes %s us | medians %.1f / %.1f, planes / tables x%.3f"
                  " (rows refined / exact distances a search: %s | %s)" % (
                      key[0], key[1], " ".join("%.0f" % x for x in w), " ".join("%.0f" % x for x in wo),
                      statistics.median(w), statistics.median(wo), ratio, work.get((key, "tables")), work.get((key, "planes"))))
        # The answers of the first process. Search number s of the thread (all of them in the
        # order sent, if every one was timed) is in pair s // 2; in the even pairs the first
        # goes by tables, in the odd ones the second (src/vindex.c).
        searches = (lines - 3 - len(first) - len(exact)) if a.statements == "serial" else -1
        rows = lambda at: [r[0] for r in json.loads(answers[at])["rows"]]
        number = lambda at: at - 3 - sum(1 for f in first + exact if f <= at)  # (the statements before it that are no searches)
        for i, (target, filt) in enumerate(parts):
            differ, found, total = 0, {"tables": 0, "planes": 0}, 0
            for j in range(len(qs)):
                at = first[i] + 2 * j
                one, two = rows(at), rows(at + 1)
                differ += one != two
                if a.recall:
                    want = set(rows(exact[i] + 2 * j))
                    total += len(want)
                    tables_first = number(at) // 2 % 2 == 0
                    found["tables" if tables_first else "planes"] += len(want & set(one))
                    found["planes" if tables_first else "tables"] += len(want & set(two))
            note = ""
            if a.recall and timed == searches:
                note = "; of the exact answers' rows found: by tables %.4f, by planes %.4f" % (
                    found["tables"] / max(total, 1), found["planes"] / max(total, 1))
            elif a.recall:
                note = "; found of the exact answers' rows: %.4f (both ways together: %d of %d searches were timed, so which went which way is not known)" % (
                    (found["tables"] + found["planes"]) / max(2 * total, 1), timed, searches)
            print("part %s:%s: %d of %d pairs gave different answers%s" % (target, filt, differ, len(qs), note))


if __name__ == "__main__":
    main()
