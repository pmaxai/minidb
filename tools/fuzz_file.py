#!/usr/bin/env python3
"""Damaged database files must give errors, never crashes.

Builds a small database (tables, indexes on a column, on an expression
and a partial one, an fts5 table, a vector index, a branch), then for N
rounds damages a copy (flipped bits, edge values in the pages' fields,
zeroed / random / swapped 4 KB pages, a cut-off end, a damaged header) and
runs queries and writes on it, in another order each time (what reads a
table whole hides what reads parts of it). A run counts as a problem when
the program dies from a signal, reports a sanitizer error, hangs, exits
non-zero, or prints other than one JSON line per statement (a file it
cannot open answers internal_error to each).
Problem files and their statements are kept as
fuzz-crashes/file_<round>_<kind>.db and .sql.

usage: tools/fuzz_file.py [--bin ./minidb-check] [--rounds 200] [--seed 1]
"""
import argparse
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile

SETUP = """
CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT, b REAL, e VECTOR(8));
CREATE INDEX ta ON t(a);
CREATE UNIQUE INDEX tl ON t(lower(a), id);
CREATE INDEX tp ON t(b) WHERE a = 'name7';
CREATE VIRTUAL TABLE d USING fts5(body);
CREATE TABLE seen(n INTEGER PRIMARY KEY, id INT);
CREATE TABLE kid(id INTEGER PRIMARY KEY, tid INT DEFAULT 5 REFERENCES t ON DELETE CASCADE, up INT REFERENCES kid(id) ON DELETE SET NULL, x, FOREIGN KEY (x) REFERENCES t(id) ON DELETE SET DEFAULT DEFERRABLE INITIALLY DEFERRED);
CREATE INDEX kt ON kid(tid);
CREATE TABLE w(k TEXT, n INT, v, PRIMARY KEY(k, n DESC), UNIQUE(v)) WITHOUT ROWID;
CREATE TRIGGER t_del AFTER DELETE ON t WHEN old.id < 200 BEGIN INSERT INTO seen(id) VALUES (old.id); END;
CREATE TRIGGER t_ins AFTER INSERT ON t BEGIN INSERT INTO d(rowid, body) VALUES (new.id + 10000, new.a); END;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<3000) INSERT INTO t SELECT x, 'name' || (x % 97), x * 0.5, vector('[' || x || ',1,2,3,4,5,6,' || (x%7) || ']') FROM c;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<2000) INSERT INTO d(rowid, body) SELECT x, 'word' || (x % 13) || ' other text ' || x FROM c;
CREATE VECTOR INDEX te ON t(e) METRIC l2;
INSERT INTO kid SELECT id, id % 300 + 1, nullif(id / 2, 0), id FROM t WHERE id < 1000;
INSERT INTO w SELECT 'k' || (id * 7 % 50), id, id * 2 FROM t WHERE id < 1500;
CREATE BRANCH b1;
USE BRANCH b1;
DELETE FROM t WHERE id % 3 = 0;
"""

QUERIES = """
SELECT count(*), sum(b) FROM t;
SELECT id FROM t WHERE a = 'name5' LIMIT 3;
SELECT id FROM t WHERE lower(a) = 'name9' AND id > 5;
SELECT id FROM t WHERE a = 'name7' AND b < 100;
SELECT count(*) FROM t x JOIN t y ON lower(y.a) = x.a AND y.id = x.id + 97 WHERE x.id < 20;
SELECT rowid FROM d WHERE d MATCH 'word3' ORDER BY rank LIMIT 3;
SELECT id FROM t ORDER BY vec_distance_l2(e, '[5,1,2,3,4,5,6,1]') LIMIT 3;
USE BRANCH b1;
SELECT count(*) FROM t;
INSERT INTO t(a) VALUES ('new');
SELECT * FROM minidb_branches;
SELECT a, count(*) FROM t GROUP BY a ORDER BY 2 DESC, a LIMIT 3;
SELECT DISTINCT a FROM t WHERE a > 'name8';
SELECT min(a), max(a) FROM t;
SELECT id, b FROM t ORDER BY a DESC LIMIT 5;
SELECT id FROM t WHERE b > 100 ORDER BY a LIMIT 3;
SELECT count(*) FROM t WHERE a IN (SELECT a FROM t WHERE id < 10);
SELECT x.id FROM t x JOIN t y ON y.id = x.id + 1 WHERE x.a = 'name5' LIMIT 5;
SELECT count(*) FROM t WHERE a LIKE '%me3%';
SELECT * FROM t WHERE id BETWEEN 1200 AND 1210;
SELECT id FROM t ORDER BY id DESC LIMIT 3;
SELECT (SELECT count(*) FROM t y WHERE y.a = x.a) FROM t x WHERE x.id < 5;
UPDATE t SET b = b + 1 WHERE a = 'name3';
DELETE FROM t WHERE id = 77;
INSERT INTO d(body) VALUES ('word3 new');
UPDATE t SET e = vector('[1,2,3,4,5,6,7,8]') WHERE id = 100;
SELECT * FROM w WHERE k = 'k7' LIMIT 3;
INSERT OR REPLACE INTO w VALUES ('k7', 100, 5), ('zz', 1, 6), ('a', 1, NULL);
UPDATE w SET n = n + 1 WHERE k = 'k9';
DELETE FROM w WHERE v = 20;
SELECT count(*), min(k), max(n) FROM w;
PRAGMA integrity_check;
PRAGMA foreign_key_check;
PRAGMA foreign_key_list(kid);
PRAGMA foreign_keys = ON;
INSERT INTO kid VALUES (5000, 299, 4, 7);
DELETE FROM t WHERE id IN (50, 77, 78);
UPDATE kid SET tid = 11 WHERE id = 60;
"""

STATEMENTS = [x.strip() + ";\n" for x in QUERIES.split(";") if x.strip()]

PAGE_HDR = 16  # (src/pager.h)
KINDS = ["flip", "flip_many", "fields", "fields", "nodes", "nodes", "zero_page", "rand_page", "trunc", "header", "swap_pages"]
EDGES = [b"\xff\xff\xff\xff", b"\0\0\0\0", b"\xff\xff\xff\x7f", b"\0\0\0\x80", b"\1\0\0\0", b"\0\0\xc0\x7f"]


def damage(base, kind, rng, ps=4096):
    b = bytearray(base)
    npages = max(1, len(b) // ps)
    if kind == "flip":
        for _ in range(rng.randint(1, 4)):
            j = rng.randrange(len(b))
            b[j] ^= 1 << rng.randrange(8)
    elif kind == "flip_many":
        for _ in range(rng.randint(10, 200)):
            b[rng.randrange(len(b))] = rng.randrange(256)
    elif kind == "fields":  # counts, lengths, page numbers, floats: bytes near a page's start, edge values
        for _ in range(rng.randint(1, 6)):
            j = rng.randrange(npages) * ps + rng.choice([rng.randrange(64), rng.randrange(64), rng.randrange(ps)])
            if rng.random() < 0.7:
                b[j] = rng.choice([0, 1, 2, 0x7F, 0x80, 0xFF, rng.randrange(256)])
            else:
                j &= ~3
                b[j:j + 4] = rng.choice(EDGES)[:len(b) - j]
    elif kind == "nodes":  # an entry of a tree's inner node: child, rows, largest rowid, generation
        nodes = [p for p in range(npages) if b[p * ps] == 2]
        for _ in range(rng.randint(1, 3) if nodes else 0):
            p = rng.choice(nodes)
            cnt = max(1, int.from_bytes(b[p * ps + 2:p * ps + 4], "little"))
            j = p * ps + PAGE_HDR + 24 * rng.randrange(min(cnt, 169)) + rng.choice([0, 4, 4, 8, 12, 16])
            old = int.from_bytes(b[j:j + 4], "little")
            new = rng.choice([int.from_bytes(rng.choice(EDGES), "little"), old + 1, old - 1, old * 2, rng.getrandbits(32), rng.randrange(npages)])
            b[j:j + 4] = (new & 0xFFFFFFFF).to_bytes(4, "little")
    elif kind == "zero_page":
        p = rng.randrange(npages)
        b[p * ps:(p + 1) * ps] = bytes(len(b[p * ps:(p + 1) * ps]))
    elif kind == "rand_page":
        p = rng.randrange(npages)
        n = len(b[p * ps:(p + 1) * ps])
        b[p * ps:(p + 1) * ps] = bytes(rng.randrange(256) for _ in range(n))
    elif kind == "trunc":
        b = b[:rng.randrange(len(b))]
    elif kind == "header":
        for _ in range(rng.randint(1, 3)):
            b[rng.randrange(min(256, len(b)))] = rng.randrange(256)
    elif kind == "swap_pages":
        p1, p2 = rng.randrange(npages), rng.randrange(npages)
        a1 = bytes(b[p1 * ps:(p1 + 1) * ps])
        b[p1 * ps:(p1 + 1) * ps] = b[p2 * ps:(p2 + 1) * ps]
        b[p2 * ps:(p2 + 1) * ps] = a1
    return bytes(b)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb-check")
    ap.add_argument("--rounds", type=int, default=200)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    binp = os.path.abspath(args.bin)
    rng = random.Random(args.seed)
    work = tempfile.mkdtemp(prefix="minidb-fuzzfile-")
    out_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fuzz-crashes")
    try:
        base_path = os.path.join(work, "base.db")
        r = subprocess.run([binp, "--json", base_path], input=SETUP, capture_output=True, text=True, timeout=300)
        if r.returncode != 0:
            print("setup failed:", r.stderr[-500:])
            return 1
        base = open(base_path, "rb").read()
        problems = 0
        for i in range(args.rounds):
            kind = rng.choice(KINDS)
            db = os.path.join(work, "c.db")
            for f in os.listdir(work):
                if f.startswith("c.db"):
                    os.remove(os.path.join(work, f))
            with open(db, "wb") as f:
                f.write(damage(base, kind, rng))
            script = "".join(rng.sample(STATEMENTS, len(STATEMENTS)))
            try:
                r = subprocess.run([binp, "--json", db], input=script, capture_output=True, text=True,
                                   timeout=60, errors="replace")
                bad = r.returncode != 0 or "Sanitizer" in r.stderr or "runtime error" in r.stderr
                why = f"exit {r.returncode}: " + r.stderr[-400:].replace("\n", " | ")
                lines = r.stdout.splitlines()
                if not bad and len(lines) != len(STATEMENTS):  # one JSON line per statement, also for a bad file
                    bad, why = True, f"{len(lines)} output lines for {len(STATEMENTS)} statements"
                for line in lines if not bad else []:
                    try:
                        json.loads(line)
                    except ValueError:
                        bad, why = True, "output is not JSON: " + line[:200]
                        break
            except subprocess.TimeoutExpired:
                bad, why = True, "timeout"
            if bad:
                problems += 1
                os.makedirs(out_dir, exist_ok=True)
                with open(db, "rb") as src, open(os.path.join(out_dir, f"file_{i}_{kind}.db"), "wb") as dst:
                    dst.write(src.read())
                with open(os.path.join(out_dir, f"file_{i}_{kind}.sql"), "w") as dst:
                    dst.write(script)
                print("PROBLEM", i, kind, why[:500])
        print(f"{args.rounds} damaged files, {problems} problems")
        return 1 if problems else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
