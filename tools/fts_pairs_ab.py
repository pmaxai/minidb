#!/usr/bin/env python3
"""The keyword index's word pairs: what a load and the first searches after it
cost, for several programs or settings in turn.

Each round starts one process per setting (a database file, as bench.py does),
loads the bench's documents with INSERTs of 500 rows, and then times batches of
searches the way bench.py times its keyword part: the bench's 200 queries (a
sixth of them phrases) for the first time and again, the keyword part of its
30 hybrid queries (LIMIT 50, with rank) for the first time and again, and 200
phrases nobody asked before. Prints the medians over the rounds, in ms, and
checks that all settings gave the same answers.

usage: tools/fts_pairs_ab.py [--rounds 7] [--docs 200000] NAME=PROGRAM[,VAR=VALUE…] …
   e.g. tools/fts_pairs_ab.py main=/tmp/main/minidb runs=./minidb lazy=./minidb,MINIDB_FTS_PAIRS=lazy
"""
import argparse
import hashlib
import json
import os
import random
import shutil
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import bench  # noqa: E402  (keyword_data, Engine: the bench's documents and its way of timing)

PARTS = ["load", "load cpu", "200 first", "200 again", "hybrid kw first", "hybrid kw again", "200 new phrases", "… again"]


def cpu_ms(pid):
    """User and system time of a process so far (threads that ended included; 10 ms steps)."""
    with open(f"/proc/{pid}/stat") as f:
        rest = f.read().rsplit(")", 1)[1].split()
    return (int(rest[11]) + int(rest[12])) * 1000.0 / os.sysconf("SC_CLK_TCK")


def one(setting, docs, queries, hybrid, phrases, work):
    program, env_more = setting
    env = dict(os.environ)
    env.update(env_more)
    e = bench.Engine(program, os.path.join(work, "kw.db"), env, work)
    out, answers = [], hashlib.sha256()
    try:
        stmts = ["CREATE VIRTUAL TABLE docs_fts USING fts5(body);"]
        for start in range(0, len(docs), 500):
            stmts.append("INSERT INTO docs_fts (rowid, body) VALUES " + ", ".join(
                f"({i + 1}, {bench.sql_text(docs[i])})" for i in range(start, min(len(docs), start + 500))) + ";")
        secs, res = e.run(stmts, 1200)
        bench.check_ok(res, "load")
        out += [secs * 1e3, cpu_ms(e.p.pid)]
        kw = "SELECT rowid FROM docs_fts WHERE docs_fts MATCH {} ORDER BY rank LIMIT 10;"
        hy = "SELECT rowid AS id, rank AS s FROM docs_fts WHERE docs_fts MATCH {} ORDER BY rank LIMIT 50;"
        for tpl, qs in ((kw, queries), (kw, queries), (hy, hybrid), (hy, hybrid), (kw, phrases), (kw, phrases)):
            secs, res = e.run([tpl.format(bench.sql_text(q)) for q in qs], 60)
            bench.check_ok(res, "search")
            out.append(secs * 1e3)
            answers.update(json.dumps([r["rows"] for r in res]).encode())
    finally:
        e.close()
    return out, answers.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=7)
    ap.add_argument("--docs", type=int, default=200_000)
    ap.add_argument("settings", nargs="+")
    args = ap.parse_args()
    settings = {}
    for s in args.settings:
        name, rest = s.split("=", 1)
        program, *env = rest.split(",")
        settings[name] = (os.path.abspath(program), dict(v.split("=", 1) for v in env))
    S = bench.SIZES["full"]
    docs, allq = bench.keyword_data(args.docs, S["kw_queries"] + S["hybrid_queries"], seed=7)
    queries, hybrid = allq[:S["kw_queries"]], allq[S["kw_queries"]:]
    r = random.Random(11)
    phrases = []
    for _ in range(200):
        words = r.choice(docs).split()
        j = r.randrange(len(words) - 1)
        phrases.append(f'"{words[j]} {words[j + 1]}"')
    times = {name: [] for name in settings}
    answers = {}
    for _ in range(args.rounds):
        for name, setting in settings.items():
            work = tempfile.mkdtemp(prefix="fts_pairs_ab")
            try:
                t, a = one(setting, docs, queries, hybrid, phrases, work)
            finally:
                shutil.rmtree(work, ignore_errors=True)
            times[name].append(t)
            answers.setdefault(name, a)
            if answers[name] != a:
                sys.exit(f"{name}: answers differ between rounds")
    print(f"{args.docs} documents, {args.rounds} rounds in turn, medians in ms")
    print(f"{'':18s}" + "".join(f"{name:>12s}" for name in settings))
    for k, part in enumerate(PARTS):
        row = [sorted(t[k] for t in times[name])[args.rounds // 2] for name in settings]
        print(f"{part:18s}" + "".join(f"{v:12.1f}" for v in row))
    same = len(set(answers.values())) == 1
    print("answers: the same in all settings" if same else f"answers DIFFER: {answers}")
    sys.exit(0 if same else 1)


if __name__ == "__main__":
    main()
