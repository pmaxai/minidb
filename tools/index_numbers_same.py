#!/usr/bin/env python3
"""Area index_numbers: method idle (what the default vector index measures on a
load's lists is measured when no input comes) must change no answer. The same
bursts of statements, with the same pauses between them, go to a process with
MINIDB_INDEX_NUMBERS=idle and to one with =create; the outputs must be the same
bytes.

The bursts: the bench's clustered vectors loaded in one statement (30,000 or
more rows, so that the load makes the lists); a pause that is none, shorter than
the 100 ms after which idle measures, one that ends while it measures (the
measuring is given up and done again later) or longer; searches without an
index; then, in most rounds, a change of the table after the numbers may have
been measured (more rows in one statement or one by one, rows deleted or
updated, a transaction rolled back, another recall target), with a pause or
none after it; CREATE VECTOR INDEX (default method, or --method); searches at
the recall targets 0.95, 0.99, 0.9 and 1 with and without filters and their
EXPLAIN QUERY PLAN (the lists and rows an approximate search expects to leave
out: the estimate's numbers); more rows after the index is there, deletes,
searches again, a second index (l2), DROP INDEX and CREATE again, a second
table loaded in two parts and indexed, with pauses of all kinds between. With
--timed also prints what CREATE VECTOR INDEX took.

Both processes run with MINIDB_STATEMENTS=serial: with statements that wait
together run side by side (the default), an approximate search now and then
answers with another row of the same recall from one run to the next, also
without this area (main de14f83, seed 113 of this tool: one LIMIT 50 search
after a DELETE, in 4 of 16 runs), and the comparison would not be one.

usage: tools/index_numbers_same.py [--bin ./minidb] [--rounds 3] [--seed 1] [--rows 30000] [--method M] [--file] [--timed]
Exit 1 if an output differs, a statement fails or the program reports anything."""
import argparse
import os
import random
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (vectors_file, read_vectors, vec_literal: the bench's data)

PAUSES = [0.0, 0.05, 0.105, 0.11, 0.12, 0.14, 0.17, 0.4]


def bursts(r, rows, method, base, queries):
    using = f" USING {method}" if method else ""
    lit = bench.vec_literal
    pause = lambda: r.choice(PAUSES)
    out = [(pause(), ["CREATE TABLE docs (id INTEGER, cat INTEGER, emb VECTOR(384));",
                      f"INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors({bench.sql_text(base)}, 384) WHERE n < {rows};"])]
    out.append((pause(), [f"SELECT id FROM docs ORDER BY vec_distance_cosine(emb, {lit(q)}) LIMIT 5;" for q in queries[:3]]))
    # the table changes after the numbers may have been measured, before an index takes them
    top = rows
    for _ in range(r.choice([0, 1, 1, 2])):
        what = r.choice(["bulk", "single", "delete", "update", "rollback", "recall", "small"])
        if what == "bulk":
            more = rows // r.choice([2, 5, 20])
            stmts = [f"INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors({bench.sql_text(base)}, 384) "
                     f"WHERE n >= {top} AND n < {top + more};"]
            top += more
        elif what == "small":
            stmts = [f"INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors({bench.sql_text(base)}, 384) "
                     f"WHERE n >= {top} AND n < {top + 40};"]
            top += 40
        elif what == "single":
            stmts = [f"INSERT INTO docs VALUES ({9000000 + i}, {i % 100}, {lit(q)});" for i, q in enumerate(r.sample(queries, 5))]
        elif what == "delete":
            stmts = [f"DELETE FROM docs WHERE id % {r.choice([3, 11, 500])} = 2;"]
        elif what == "update":
            stmts = [f"UPDATE docs SET emb = {lit(r.choice(queries))} WHERE id = {r.randrange(rows)};",
                     f"UPDATE docs SET cat = cat + 1 WHERE id = {r.randrange(rows)};"]
        elif what == "rollback":
            stmts = ["BEGIN;", f"DELETE FROM docs WHERE id < {rows // 3};", "ROLLBACK;"]
        else:
            stmts = [f"PRAGMA vector_recall = {r.choice(['0.9', '1', '0.99'])};"]
        out.append((pause(), stmts))
    out.append((pause(), [f"CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine{using};"]))

    def searches(qs):
        s = []
        for target in ("0.95", "0.99", "0.9", "1"):
            s.append(f"PRAGMA vector_recall = {target};")
            for q in qs:
                where = r.choice(["", "", " WHERE cat < 50", " WHERE cat = 7", " WHERE cat < 10"])
                k = r.choice([1, 10, 10, 50])
                sel = (f"SELECT id, round(vec_distance_cosine(emb, {lit(q)}), 6) FROM docs{where} "
                       f"ORDER BY vec_distance_cosine(emb, {lit(q)}) LIMIT {k};")
                s.append(sel)
                if r.random() < 0.3:
                    s.append("EXPLAIN QUERY PLAN " + sel)
        return s

    out.append((pause(), searches(r.sample(queries, 12))))
    more = rows // r.choice([3, 10, 40])
    out.append((pause(), [f"INSERT INTO docs (id, cat, emb) SELECT n + 5000000, n % 100, v FROM read_vectors({bench.sql_text(base)}, 384) "
                          f"WHERE n >= {top} AND n < {top + more};"]))
    out.append((pause(), searches(r.sample(queries, 6))))
    out.append((pause(), [f"DELETE FROM docs WHERE id % {r.choice([2, 7, 50])} = 1;"] + searches(r.sample(queries, 6))))
    out.append((pause(), ["CREATE VECTOR INDEX docs_l2 ON docs (emb) METRIC l2;"] +
                [f"SELECT id FROM docs ORDER BY vec_distance_l2(emb, {lit(q)}) LIMIT 5;" for q in queries[:3]]))
    out.append((pause(), ["DROP INDEX docs_emb;"]))
    out.append((pause(), [f"CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine{using};"] + searches(r.sample(queries, 6))))
    # a second table, loaded in two parts with a pause between; searched without an index, then with one
    out.append((pause(), ["CREATE TABLE more (id INTEGER, emb VECTOR(384));",
                          f"INSERT INTO more (id, emb) SELECT n, v FROM read_vectors({bench.sql_text(base)}, 384) WHERE n < {rows};"]))
    out.append((pause(), [f"INSERT INTO more (id, emb) SELECT n, v FROM read_vectors({bench.sql_text(base)}, 384) "
                          f"WHERE n >= {rows} AND n < {rows + rows // r.choice([2, 8, 100])};"]))
    out.append((pause(), ["PRAGMA vector_recall = 0.95;"] +
                [f"SELECT id FROM more ORDER BY vec_distance_cosine(emb, {lit(q)}) LIMIT 10;" for q in queries[:4]]))
    out.append((pause(), [f"CREATE VECTOR INDEX more_emb ON more (emb) METRIC cosine{using};"]))
    for target in ("0.95", "0.99"):
        out.append((pause(), [f"PRAGMA vector_recall = {target};"] +
                    [f"SELECT id, round(vec_distance_cosine(emb, {lit(q)}), 6) FROM more ORDER BY vec_distance_cosine(emb, {lit(q)}) LIMIT 10;"
                     for q in r.sample(queries, 8)] +
                    [f"EXPLAIN QUERY PLAN SELECT id FROM more ORDER BY vec_distance_cosine(emb, {lit(queries[0])}) LIMIT 10;"]))
    return out


def run(binary, parts, env, timed, path=None):
    p = subprocess.Popen([binary, "--json"] + ([path] if path else []), stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    lines, errs = [], []

    def read():
        for raw in p.stdout:
            lines.append((time.perf_counter(), raw))
    t = threading.Thread(target=read, daemon=True)
    t.start()
    te = threading.Thread(target=lambda: errs.append(p.stderr.read()), daemon=True)
    te.start()
    sent = {}
    n = 0
    for pause, stmts in parts:
        if timed and stmts[0].startswith("CREATE VECTOR INDEX docs_emb"):
            while len(lines) < n:  # (the answers before it are in)
                time.sleep(0.001)
            sent[n] = time.perf_counter()
        p.stdin.write(("\n".join(stmts) + "\n").encode())
        p.stdin.flush()
        n += len(stmts)
        time.sleep(pause)
    p.stdin.close()
    p.wait()
    t.join()
    te.join()
    took = [f"{(lines[i][0] - at) * 1e3:.1f} ms" for i, at in sent.items() if i < len(lines)]
    return b"".join(raw for _, raw in lines), p.returncode, errs[0] if errs else b"", took


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rows", type=int, default=30000)
    ap.add_argument("--method")
    ap.add_argument("--file", action="store_true", help="on a database file (a new one for each run)")
    ap.add_argument("--timed", action="store_true")
    a = ap.parse_args()
    S = bench.SIZES["full"]
    base = bench.vectors_file("base", S["vectors"], 1, 42)
    queries = bench.read_vectors(bench.vectors_file("queries", 200, 2, 42))
    bad = total = 0
    for seed in range(a.seed, a.seed + a.rounds):
        parts = bursts(random.Random(seed), a.rows, a.method, base, queries)
        outs = []
        for numbers in ("idle", "create"):
            env = dict(os.environ, MINIDB_INDEX_NUMBERS=numbers, MINIDB_STATEMENTS="serial")
            with tempfile.TemporaryDirectory() as d:
                out, code, err, took = run(os.path.abspath(a.bin), parts, env, a.timed, os.path.join(d, "t.db") if a.file else None)
            if code != 0 or err.strip():
                sys.exit(f"seed {seed}, {numbers}: exit {code}\n{err.decode('utf-8', 'replace')[-2000:]}")
            if a.timed:
                print(f"seed {seed}, {numbers}: pauses {[p for p, _ in parts[:3]]}, CREATE VECTOR INDEX {', '.join(took)}")
            outs.append(out.decode())
        sql = [s for _, part in parts for s in part]
        total += len(sql)
        if outs[0] != outs[1]:
            bad += 1
            x, y = outs[0].splitlines(), outs[1].splitlines()
            i = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), min(len(x), len(y)))
            print(f"seed {seed}: line {i + 1} differs: {sql[i][:160] if i < len(sql) else ''}\n  idle   {x[i][:300] if i < len(x) else ''}\n"
                  f"  create {y[i][:300] if i < len(y) else ''}")
        elif '"ok": false' in outs[0]:
            bad += 1
            print(f"seed {seed}: a statement failed: {[l for l in outs[0].splitlines() if 'false' in l][0][:300]}")
    print(f"{a.rounds} rounds, {total} statements, {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
