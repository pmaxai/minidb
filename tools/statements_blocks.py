#!/usr/bin/env python3
"""Area statements: what a block of waiting SELECTs takes as tests/bench.py
measures it (its own Engine class: a pipe each way, a thread that reads the
answers), for each method in turn. A block is sent at once, timed from the
first byte sent to the last answer parsed, and every query is sent only
once (the bench's 200 query vectors are too few: 5000 are made the same
way), with a pause before each block as the bench has one before each
measured part.

    python3 tools/statements_blocks.py [--kind vec|keyword] [--methods ahead,batched]
        [--rounds 3] [--blocks 30] [--block 50] [--idle 0.05] [--memory]
        [--rows 1000000] [--target 0.95] [--where " WHERE cat < 10"] [--env NAME=VALUE ...]

A method may carry settings: batched:MINIDB_STATEMENTS_BATCH=8. Prints the
median and the best block of every method (milliseconds), all rounds
together, and the medians of each round. The data files come from
tests/bench.py (made on first use, as there).
"""
import argparse
import os
import shutil
import statistics
import struct
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (Engine, vectors_file, keyword_data, vec_literal, sql_text)


def vec_setup(a):
    base = bench.vectors_file("scale", 1000000, 21, 42)
    qfile = bench.vectors_file("blocks_queries", 5000, 22, 42)
    with open(qfile, "rb") as f:
        data = f.read()
    setup = ["CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR(384));",
             "INSERT INTO docs (id, cat, sub, emb) SELECT n, n % 100, n % 1000, v FROM "
             f"read_vectors('{base}', 384) LIMIT {a.rows};",
             "CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;", f"PRAGMA vector_recall = {a.target};"]

    def query(i):
        q = struct.unpack_from("<384f", data, (i % 5000) * 384 * 4)
        return f"SELECT id FROM docs{a.where} ORDER BY vec_distance_cosine(emb, {bench.vec_literal(q)}) LIMIT 10;"
    return setup, query


def keyword_setup(a):
    n = 200000
    docs, queries = bench.keyword_data(n, 6000, seed=7)
    setup = ["CREATE VIRTUAL TABLE docs_fts USING fts5(body);"]
    for start in range(0, n, 500):
        setup.append("INSERT INTO docs_fts (rowid, body) VALUES " + ", ".join(
            f"({i + 1}, {bench.sql_text(docs[i])})" for i in range(start, min(n, start + 500))) + ";")

    def query(i):
        return (f"SELECT rowid FROM docs_fts WHERE docs_fts MATCH {bench.sql_text(queries[i % 6000])} "
                "ORDER BY rank LIMIT 10;")
    return setup, query


def one_process(a, method, setup, query, first):
    """The blocks' times (ms) of one process with this method."""
    env = dict(os.environ)
    name, *settings = method.split(":")
    env["MINIDB_STATEMENTS"] = name
    for s in settings + a.env:
        k, v = s.split("=", 1)
        env[k] = v
    work = tempfile.mkdtemp(prefix="blocks-")
    e = bench.Engine(a.bin, None if a.memory else os.path.join(work, "db.minidb"), env, work)
    try:
        _, r = e.run(setup, 1200)
        bench.check_ok(r, "setup")
        _, r = e.run([query(i) for i in range(first, first + 20)], 600)  # (the first searches set up caches)
        bench.check_ok(r, "first queries")
        times = []
        for b in range(a.blocks):
            stmts = [query(first + 20 + b * a.block + i) for i in range(a.block)]
            if a.idle:
                time.sleep(a.idle)
            secs, r = e.run(stmts, 600)
            bench.check_ok(r, "block")
            times.append(secs * 1e3)
        return times
    finally:
        e.close()
        shutil.rmtree(work, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--kind", default="vec", choices=["vec", "keyword"])
    ap.add_argument("--methods", default="ahead,batched")
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--blocks", type=int, default=30)
    ap.add_argument("--block", type=int, default=50)
    ap.add_argument("--idle", type=float, default=0.05)
    ap.add_argument("--memory", action="store_true", help="no database file")
    ap.add_argument("--rows", type=int, default=1000000)
    ap.add_argument("--target", default="0.95")
    ap.add_argument("--where", default="")
    ap.add_argument("--env", action="append", default=[], help="NAME=VALUE for every method")
    a = ap.parse_args()
    setup, query = (vec_setup if a.kind == "vec" else keyword_setup)(a)
    methods = a.methods.split(",")
    times = {m: [] for m in methods}
    rounds = {m: [] for m in methods}
    for rnd in range(a.rounds):
        for m in methods:
            t = one_process(a, m, setup, query, rnd * (20 + a.blocks * a.block))
            times[m] += t
            rounds[m].append(statistics.median(t))
    print(f"{a.kind}: blocks of {a.block}, {a.blocks} blocks x {a.rounds} rounds, pause {a.idle} s, "
          f"{'memory' if a.memory else 'file'}{', ' + a.where.strip() if a.where else ''}")
    ref = statistics.median(times[methods[0]])
    for m in methods:
        med = statistics.median(times[m])
        print(f"  {m:40} median {med:6.2f} ms  best {min(times[m]):6.2f}  x{ref / med:4.2f}   rounds: "
              + " ".join(f"{x:.2f}" for x in rounds[m]))


if __name__ == "__main__":
    main()
