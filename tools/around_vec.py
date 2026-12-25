#!/usr/bin/env python3
"""tools/around.py for searches by meaning: queries around every query of the
public tests of stages 3, 7 and 11 and the hybrid ones of stage 8. SQLite
gets the vector functions from here (Python, 32-bit floats as minidb stores
them), embed() from minidb itself, read_vectors() as a table; what only
minidb knows (vector indexes, PRAGMA, EXPLAIN) is left out there. minidb runs
with recall 1, so its answers have to be the exact ones, with an index or
without. Reals are compared to a relative 1e-5.

usage: tools/around_vec.py [--bin ./minidb] [--seed 1] [--each 3] [--stages 3,7,8,11] [--files WORD] [--keep DIR]"""
import argparse
import glob
import json
import math
import os
import random
import re
import sqlite3
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import around as queries  # noqa: E402
from mutdiff import REPO, testrun  # noqa: E402

# (texts of distances differ in their last digits)
queries.FUNCS = [f for f in queries.FUNCS if not re.match(r"length|substr|hex|instr|unicode|replace|quote|typeof", f)]
ONLY_HERE = re.compile(r"\s*(CREATE\s+VECTOR\s+INDEX|PRAGMA|EXPLAIN|DROP\s+INDEX)", re.I)
READ = re.compile(r"read_vectors\s*\(\s*'([^']*)'\s*,\s*(\d+)\s*\)", re.I)


class Embedder:
    """embed() by a minidb that stays there"""

    def __init__(self, binp):
        self.p = subprocess.Popen([binp, "--requests"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.kept = {}

    def __call__(self, *args):
        if args not in self.kept:
            self.p.stdin.write(json.dumps({"sql": "SELECT embed(%s)" % ", ".join("?" * len(args)), "params": list(args)}) + "\n")
            self.p.stdin.flush()
            a = json.loads(self.p.stdout.readline())
            if not a["ok"]:
                raise ValueError(a["error"]["message"])
            v = a["rows"][0][0]
            self.kept[args] = v and pack(v["vector"])
        return self.kept[args]


def pack(x):
    return struct.pack("<%df" % len(x), *x)


def unpack(v):
    """the numbers of a vector, or of its text"""
    if isinstance(v, str):
        v = pack(json.loads(v))
    return struct.unpack("<%df" % (len(v) // 4), v)


def distance(cosine):
    def f(a, b):
        if a is None or b is None:
            return None
        a, b = unpack(a), unpack(b)
        if len(a) != len(b):
            raise ValueError("dimensions")
        if not cosine:
            return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))
        d = math.sqrt(sum(x * x for x in a) * sum(y * y for y in b))
        return None if d == 0 else 1 - sum(x * y for x, y in zip(a, b)) / d
    return f


def connect(embed):
    db = sqlite3.connect(":memory:", isolation_level=None, cached_statements=0)
    each = lambda f: lambda v: None if v is None else f(v)
    for name, n, f in [("vector", 1, each(lambda v: pack(unpack(v)))), ("vec_distance_cosine", 2, distance(True)), ("vec_distance_l2", 2, distance(False)),
                       ("vec_dims", 1, each(lambda v: len(unpack(v)))), ("vec_to_json", 1, each(lambda v: json.dumps(list(unpack(v))))), ("embed", -1, embed)]:
        db.create_function(name, n, f, deterministic=True)
    return db


def plain(v):
    """a value of either side: vectors, and their texts, as {"vector": …}"""
    if isinstance(v, bytes):
        return {"vector": list(unpack(v))} if v and len(v) % 4 == 0 else {"blob": v.hex()}
    if isinstance(v, str) and re.match(r"\[-?\d", v):
        try:
            x = json.loads(v)
            if x and all(isinstance(y, (int, float)) for y in x):
                return {"vector": x}
        except ValueError:
            pass
    return v


def alike(st, ref, got):
    ref, got = ([[plain(v) for v in row] for row in x] for x in (ref, got))
    if len(ref) != len(got):
        return False
    if not re.search(r"ORDER BY(?!.*\bOVER\b)[^()]*(\([^()]*(\([^()]*\)[^()]*)*\)[^()]*)*$", st, re.I | re.S):
        ref, got = sorted(ref, key=testrun.sort_key), sorted(got, key=testrun.sort_key)
    same = lambda a, b: all(len(x) == len(y) and all(testrun.values_equal(p, q, 1e-5) for p, q in zip(x, y)) for x, y in zip(a, b))
    cut = lambda rows: [[re.sub(r"\.(\d{4})\d+", r".\1", v) if isinstance(v, str) else v for v in row] for row in rows]
    short = lambda rows: [[re.sub(r"-?\d+\.\d{8,}", lambda m: "%.9g" % float(m.group()), v) if isinstance(v, str) else v for v in row] for row in rows]
    return same(ref, got) or same(cut(ref), cut(got)) or same(short(ref), short(got))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--each", type=int, default=3)
    ap.add_argument("--stages", default="3,7,8,11")
    ap.add_argument("--files", default="")
    ap.add_argument("--keep", metavar="DIR", help="writes a script for each difference there")
    ap.add_argument("--show", type=int, default=20)
    args = ap.parse_args()
    r = random.Random(args.seed)
    embed = Embedder(args.bin)
    total = diff = 0
    for path in [p for s in args.stages.split(",") for p in sorted(glob.glob(os.path.join(REPO, "tests", "stage" + s, "*.test")))]:
        text = open(path, encoding="utf-8").read()
        if args.files not in path or not re.search(r"vec_|embed", text):
            continue
        db = connect(embed)
        stmts, refs, indexes, tables = [], [], set(), {}

        def read(sql):
            for m in READ.finditer(sql):
                if m.groups() not in tables:
                    name = tables[m.groups()] = "rv_%d" % len(tables)
                    data, d = open(m[1], "rb").read(), int(m[2]) * 4
                    db.execute("CREATE TABLE %s (n INTEGER, v)" % name)
                    db.executemany("INSERT INTO %s VALUES (?, ?)" % name, ((k, data[k * d:k * d + d]) for k in range(len(data) // d)))

        def ask(sql):
            try:
                read(sql)
                cur = db.execute(READ.sub(lambda m: tables[m.groups()], sql))
                return True, [list(x) for x in cur], len(cur.description or []), ""
            except (sqlite3.Error, OverflowError, ValueError, OSError) as e:
                return False, None, 0, str(e)

        for b in testrun.parse_test_file(path):
            if b.kind not in ("statement", "query"):
                continue
            sql = b.sql.replace("{dir}", os.path.dirname(path))
            if ONLY_HERE.match(sql) or "error" in b.header:
                stmts.append(sql)
                refs.append(None)
                continue
            ok, rows, n, err = ask(sql)
            if re.search(r"no such (function|module)|minidb_|no such table: minidb", err + sql):
                continue
            stmts.append(sql)
            refs.append((ok, rows, err) if not re.search("typeof|fingerprint", sql) else None)
            if not ok or not n or not re.match(r"\s*(SELECT|WITH|VALUES)", sql, re.I) or re.search(r"random|now|changes\(|current_|last_insert|typeof", sql, re.I):
                continue
            near = [[round(v, 3) if isinstance(v, float) else v for v in x] for x in rows]
            leave = {i + 1 for i in range(n) if any(isinstance(plain(x[i]), dict) for x in rows)}
            for _ in range(args.each):
                for st in queries.around(sql, n, near, r, leave):
                    ok, got, _n, err = ask(st)
                    stmts.append(st)
                    refs.append((ok, got, err))
        env = dict(os.environ, MINIDB_VECTOR_RECALL="1")
        out = subprocess.run([args.bin, "--json"], input="\n".join(s.rstrip().rstrip(";") + ";" for s in stmts) + "\n", capture_output=True, text=True, env=env).stdout.splitlines()
        if len(out) != len(stmts):
            print("PROBLEM", os.path.basename(path), "outputs", len(out), "for", len(stmts))
            diff += 1
            continue
        for at, (st, ref, line) in enumerate(zip(stmts, refs, out)):
            total += 1
            m = json.loads(line)
            if ref is None or (not ref[0] and not m["ok"]) or (ref[0] and m["ok"] and alike(st, ref[1], m.get("rows", []))):
                continue
            diff += 1
            if args.keep:
                with open("%s/vec-%s-%d.sql" % (args.keep, os.path.basename(path), at), "w") as f:
                    f.write(";\n".join(s.strip().rstrip(";") for k, s in enumerate(stmts[:at + 1]) if k == at or not re.match(r"\s*(WITH|SELECT)", s, re.I)) + ";\n")
            if diff <= args.show:
                show = lambda rows: re.sub(r"\[(-?\d+\.\d+, ){3}[^\]]*\]", "[…]", str(rows))[:300]
                print("DIFF", os.path.basename(path), "|", re.sub(r"'\[[^']{40,}'", "'[…]'", re.sub(r"\s+", " ", st))[:700])
                print("   sqlite", "error: " + ref[2] if not ref[0] else show(ref[1][:6]))
                print("   minidb", show(m.get("rows", [])[:6]) if m["ok"] else "error: " + m["error"]["message"])
            if re.match(r"\s*(INSERT|UPDATE|DELETE|CREATE|DROP|ALTER|REPLACE)", st, re.I) and m["ok"] != ref[0]:
                break  # (the tables differ from here)
    print("%d statements, %d differ" % (total, diff))
    return 1 if diff else 0


if __name__ == "__main__":
    sys.exit(main())
