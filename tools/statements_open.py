#!/usr/bin/env python3
"""Area statements: waiting SELECTs on a file that a new process has just
opened. Its tables are in the file at first; each thread reads what its
statement needs there, and one of them reads a table whole in the end
(store_ready), while the others go on.

1. Blocks of 8 to 150 queries of many kinds (by key and index, groups, joins,
   keyword and vector searches, subqueries, windows, errors), each block to a
   new process with four threads: the methods batched and parallel must
   print what serial prints.
2. The same while another process moves amounts between rows and adds and
   deletes others, commit by commit: each answer must come from one state of
   the file (the sum never changes), though pages are freed and written anew.

    python3 tools/statements_open.py [--seed N] [--rounds 10] [--commits 4] [--bin ./minidb] [--rows N]

With --bin ./minidb-threads or ./minidb-check a report on standard error
fails it, too. Exit status 1 if anything differs."""
import argparse
import json
import os
import random
import subprocess
import sys
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = "ant bee cat dog elk fox gnu hen".split()


def vec(r):
    return "'[%s]'" % ",".join("%.3f" % r.gauss(0, 1) for _ in range(8))


def setup(r, n):
    s = ["CREATE TABLE a(id INTEGER PRIMARY KEY, g INT, v REAL, name TEXT, note TEXT);", "CREATE TABLE b(id INTEGER PRIMARY KEY, aid INT, q INT, tag TEXT);",
         "CREATE TABLE c(k TEXT PRIMARY KEY, x INT) WITHOUT ROWID;", "CREATE VIRTUAL TABLE f USING fts5(body);", "CREATE TABLE e(id INTEGER PRIMARY KEY, emb VECTOR(8), cat INT);"]
    for share, q in ((0.7, "INDEX ag ON a(g)"), (0.5, "INDEX an ON a(lower(name))"), (0.5, "INDEX ba ON b(aid)"), (0.5, "INDEX bq ON b(q) WHERE q > 50"),
                     (0.7, "VECTOR INDEX ee ON e(emb) METRIC cosine")):
        if r.random() < share:
            s.append("CREATE %s;" % q)
    rows = {"a": lambda i: "(%d, %d, %.3f, '%s%d', '%s')" % (i, r.randrange(20), r.random() * 100, r.choice(WORDS), r.randrange(50), r.choice(WORDS) * 9),
            "b": lambda i: "(%d, %d, %d, '%s')" % (i, r.randrange(n) + 1, r.randrange(100), r.choice(WORDS)),
            "c": lambda i: "('k%d', %d)" % (i, r.randrange(100)),
            "e": lambda i: "(%d, %s, %d)" % (i, vec(r), r.randrange(10)),
            "f(rowid, body)": lambda i: "(%d, '%s')" % (i, " ".join(r.choices(WORDS, k=5)))}
    for t, row in rows.items():
        for k in range(1, n, 500):
            s.append("INSERT INTO %s VALUES %s;" % (t, ", ".join(row(i) for i in range(k, min(n, k + 500)))))
    return s


def query(r, n):
    v, w = vec(r), r.choice(WORDS)
    return r.choice([
        "SELECT * FROM a WHERE id = %d;" % r.randrange(n),
        "SELECT id, name FROM a WHERE g = %d ORDER BY id LIMIT 5;" % r.randrange(20),
        "SELECT count(*), sum(v) FROM a WHERE v > %d;" % r.randrange(100),
        "SELECT g, count(*), max(name) FROM a GROUP BY g ORDER BY g;",
        "SELECT a.name, b.tag FROM a JOIN b ON b.aid = a.id WHERE b.q = %d ORDER BY b.id LIMIT 9;" % r.randrange(100),
        "SELECT a.g, sum(b.q) FROM a JOIN b ON b.aid = a.id GROUP BY a.g ORDER BY 1;",
        "SELECT x FROM c WHERE k = 'k%d';" % r.randrange(n),
        "SELECT count(*) FROM c WHERE x < %d;" % r.randrange(100),
        "SELECT rowid FROM f WHERE f MATCH '%s' ORDER BY rank, rowid LIMIT 5;" % w,
        "SELECT count(*) FROM f WHERE f MATCH '%s AND fox';" % w,
        "SELECT id FROM e ORDER BY vec_distance_cosine(emb, %s), id LIMIT 5;" % v,
        "SELECT id FROM e WHERE cat = %d ORDER BY vec_distance_cosine(emb, %s), id LIMIT 5;" % (r.randrange(10), v),
        "SELECT id FROM e ORDER BY vec_distance_l2(emb, %s), id LIMIT 3;" % v,
        "SELECT id FROM a WHERE lower(name) = '%s7' ORDER BY id;" % w,
        "SELECT name FROM a WHERE id IN (SELECT aid FROM b WHERE q = %d) ORDER BY id LIMIT 7;" % r.randrange(100),
        "SELECT count(*) FROM b WHERE q > 60;",
        "SELECT id, (SELECT count(*) FROM b WHERE b.aid = a.id) FROM a ORDER BY id DESC LIMIT 4;",
        "SELECT max(id) FROM b;",
        "SELECT note FROM a ORDER BY name, id LIMIT 3;",
        "SELECT a.id FROM a LEFT JOIN b ON b.aid = a.id WHERE b.id IS NULL ORDER BY a.id LIMIT 6;",
        "SELECT e.id, a.name FROM e JOIN a ON a.id = e.id ORDER BY vec_distance_cosine(e.emb, %s), e.id LIMIT 4;" % v,
        "SELECT id, row_number() OVER (PARTITION BY g ORDER BY v, id) FROM a WHERE id < 40 ORDER BY id;",
        "SELECT nosuch FROM a;"])


def ask(binary, db, text, method):
    env = dict(os.environ, MINIDB_STATEMENTS=method, MINIDB_STATEMENTS_MIN_US="0", MINIDB_THREADS="4", MINIDB_VECTOR_RECALL="1")
    p = subprocess.run([binary, "--json", db], input=text.encode(), capture_output=True, env=env)
    bad = ""
    if p.returncode or p.stderr:
        bad = "exit %d %s" % (p.returncode, p.stderr[:3000].decode(errors="replace"))
    return p.stdout.decode().splitlines(), bad


def blocks(binary, seed, rows):
    """(queries, differences) of one file"""
    r = random.Random(seed)
    n, asked, bad = rows or r.choice([300, 2000, 6000]), 0, 0
    with tempfile.TemporaryDirectory() as d:
        db = os.path.join(d, "x.db")
        subprocess.run([binary, "--json", db], input="\n".join(setup(r, n)).encode(), stdout=subprocess.DEVNULL)
        for _ in range(4):
            qs = [query(r, n) for _ in range(r.choice([8, 40, 150]))]
            out = {m: ask(binary, db, "\n".join(qs) + "\n", m) for m in ("serial", "batched", "parallel")}
            asked += len(qs)
            for m, (got, died) in out.items():
                want = out["serial"][0]
                if died or len(got) != len(qs) or got != want:
                    bad += 1
                    k = next((i for i, (x, y) in enumerate(zip(want, got)) if x != y), min(len(want), len(got)))
                    print("seed %d, %s: %s\n  serial %s\n  %s %s\n%s" % (seed, m, qs[min(k, len(qs) - 1)], "".join(want[k:k + 1])[:300], m, "".join(got[k:k + 1])[:300], died))
    return asked, bad


def commits(binary, seed, rows):
    """(answers, those of no state) while another process commits"""
    r = random.Random(seed)
    n, asked, bad = rows or r.choice([2000, 6000, 20000]), 0, 0
    with tempfile.TemporaryDirectory() as d:
        db = os.path.join(d, "x.db")
        s = ["CREATE TABLE a(id INTEGER PRIMARY KEY, g INT, v INT, t TEXT);", "CREATE INDEX ag ON a(g);", "CREATE TABLE z(id INTEGER PRIMARY KEY, t TEXT);"]
        for k in range(1, n + 1, 500):
            s.append("INSERT INTO a VALUES %s;" % ", ".join("(%d, %d, 100, '%s')" % (i, i % 7, r.choice(WORDS) * 5) for i in range(k, min(n + 1, k + 500))))
        subprocess.run([binary, "--json", db], input="\n".join(s).encode(), stdout=subprocess.DEVNULL)
        stop = threading.Event()
        w = subprocess.Popen([binary, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        done = [0]

        def write():
            while not stop.is_set():
                x, i, j = r.randrange(50), r.randrange(n) + 1, r.randrange(n) + 1
                t = ("BEGIN; UPDATE a SET v = v - %d WHERE id = %d; UPDATE a SET v = v + %d WHERE id = %d; INSERT INTO z(t) VALUES ('%s'); "
                     "DELETE FROM z WHERE id < (SELECT max(id) FROM z) - 20; COMMIT;\n") % (x, i, x, j, "zebra" * r.randrange(1, 900))
                w.stdin.write(t.encode())
                w.stdin.flush()
                for _ in range(6):
                    w.stdout.readline()
                done[0] += 1

        t = threading.Thread(target=write)
        t.start()
        want = {"SELECT sum(v), count(*) FROM a;": [[100 * n, n]], "SELECT sum(x), sum(c) FROM (SELECT g, sum(v) AS x, count(*) AS c FROM a GROUP BY g);": [[100 * n, n]],
                "SELECT sum(v) FROM a WHERE g IN (0, 1, 2, 3, 4, 5, 6);": [[100 * n]], "SELECT (SELECT sum(v) FROM a WHERE g < 3) + (SELECT sum(v) FROM a WHERE g >= 3);": [[100 * n]],
                "SELECT count(*) FROM a WHERE g = 2;": [[len([i for i in range(1, n + 1) if i % 7 == 2])]], "SELECT id FROM a WHERE g = 3 ORDER BY id LIMIT 2;": [[3], [10]],
                "SELECT count(*) = 21 OR count(*) = max(id) OR count(*) = 0 FROM z;": None}
        for _ in range(6):
            qs = [r.choice(list(want)) for _ in range(r.choice([10, 60]))]
            got, died = ask(binary, db, "\n".join(qs) + "\n", r.choice(["batched", "parallel"]))
            asked += len(qs)
            if died or len(got) != len(qs):
                bad += 1
                print("commits, seed %d: %d answers for %d queries %s" % (seed, len(got), len(qs), died))
            for q, line in zip(qs, got):
                rows_ = json.loads(line).get("rows")
                if rows_ is None or (want[q] is not None and rows_ != want[q]):
                    bad += 1
                    print("commits, seed %d: %s\n  %s" % (seed, q, line[:300]))
        stop.set()
        t.join()
        w.stdin.close()
        w.wait()
    return asked, bad, done[0]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--commits", type=int, default=4)
    ap.add_argument("--rows", type=int, default=0, help="per table (default: 300 to 20,000 at random)")
    a = ap.parse_args()
    asked = bad = made = 0
    for seed in range(a.seed, a.seed + a.rounds):
        n, b = blocks(a.bin, seed, a.rows)
        asked, bad = asked + n, bad + b
        if bad > 5:
            break
    for seed in range(a.seed, a.seed + a.commits):
        if bad > 5:
            break
        n, b, c = commits(a.bin, seed, a.rows)
        asked, bad, made = asked + n, bad + b, made + c
    print("%d queries, %d commits beside them, %d bad" % (asked, made, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
