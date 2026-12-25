#!/usr/bin/env python3
"""Checks the vector top-k pushdown (vecscan.c scan_vec_topk): every query
`… ORDER BY vec_distance_*(…) … LIMIT k` must print exactly what the same
query prints with the distance written `(… + 0)`, which the pushdown does
not recognise but which orders identically (d + 0 = d). Random tables hold
duplicate vectors (ties), NULLs, zero vectors (cosine NULL) and sometimes
a vector of the wrong size (an error either way); queries vary the metric,
argument order, WHERE (also narrowing ones: rowid ranges, IN lists),
DESC, OFFSET, secondary ORDER BY terms and aliases. In a third of the
queries WHERE also compares the distance (or another one) with a number,
with and without ORDER BY that distance, also counted, or through a
subquery's name for it. Some tables have a vector index (recall target 1),
and rows get, lose and change their vectors on the way. --rows N: at least N rows (default 70 to 400; the
filter by distance starts at 1024, the int8 copy at 16384).

usage: tools/probe_vec_topk.py [--bin ./minidb] [--rounds 20] [--seed 1] [--rows N]
Exit 1 if any output differs."""
import argparse
import random
import subprocess
import sys


def vec(rng, d):
    return "[" + ",".join(str(rng.choice([-1, 0, 1, 2, 0.5, -0.25])) for _ in range(d)) + "]"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rows", type=int, default=0)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    bad = total = 0
    for _ in range(a.rounds):
        d = rng.randint(2, 6)
        n = rng.randint(70, 400) if not a.rows else rng.randint(a.rows, a.rows * 3 // 2)
        ipk = rng.random() < 0.5
        cat_type = rng.choice(["INTEGER", "INTEGER", "REAL", "TEXT", "", "NUMERIC"])
        mixed = rng.random() < 0.4  # cat also holds text, reals and NULLs
        setup = [f"CREATE TABLE t (id INTEGER{' PRIMARY KEY' if ipk else ''}, cat {cat_type}, e VECTOR({d}));"]
        rows = []
        pool = [vec(rng, d) for _ in range(rng.randint(5, 60))]
        odd = rng.random() < 0.5  # NULL / zero / wrong-sized vectors (the pushdown then steps aside)
        for i in range(n):
            r = rng.random() if odd else 1.0
            if r < 0.03:
                v = "NULL"
            elif r < 0.05:
                v = "'[" + ",".join("0" for _ in range(d)) + "]'"
            elif r < 0.052 and rng.random() < 0.3 and n < 1000:  # (makes the INSERT fail)
                v = "'" + vec(rng, d + 1) + "'"
            else:
                v = "'" + rng.choice(pool) + "'"
            cat = str(rng.randint(0, 9))
            if mixed:
                cat = rng.choice([cat, cat, f"'{cat}'", "'x'", f"{cat}.5", "NULL", f"'{cat}.0'"])
            rows.append(f"({i + 1}, {cat}, {v})")
        setup.append("INSERT INTO t VALUES " + ", ".join(rows) + ";")
        if rng.random() < 0.4:
            setup += [f"CREATE VECTOR INDEX vi ON t (e) METRIC {rng.choice(['cosine', 'l2'])};", "PRAGMA vector_recall = 1;"]
        qs = []
        for i in range(30):
            if i in (10, 15, 20, 25):  # rows get, lose or change their vector (half of a pair does nothing)
                v = rng.choice(["NULL", f"'{rng.choice(pool)}'", "'[" + ",".join("0" for _ in range(d)) + "]'"])
                qs.append((rng.choice([f"UPDATE t SET e = {v} WHERE id % {rng.choice([7, 50, 400])} = 3;", f"DELETE FROM t WHERE id % {rng.choice([11, 60])} = 5;",
                                       f"INSERT INTO t (id, e) SELECT id + {i} * 1000000, CASE id % 3 WHEN 0 THEN e END FROM t WHERE id % {rng.choice([9, 40])} = 1;"]), "SELECT 0;"))
            fn = rng.choice(["vec_distance_cosine", "vec_distance_l2"])
            q = "[" + ",".join("0" * d) + "]" if rng.random() < 0.06 else rng.choice(pool) if rng.random() < 0.8 else vec(rng, d)
            qlit = rng.choice([f"'{q}'", f"vector('{q}')"])
            args = ("e", qlit) if rng.random() < 0.7 else (qlit, "e")
            dist = f"{fn}({args[0]}, {args[1]})"
            # half of them as a score made of the distance (score.c); max(d, d) is d, and not recognised
            score = rng.choice(["{}"] * 9 + ["1 - {}", "1 - {}", "(1 - {}) * 100", "1 / (1 + {})", "1.0 / (0.5 + {})", "-{}", "{} * 2 + 1", "round({}, 1)", "round(1 - {}, 2)", "1 - {} / 2", "{} - 1", "3 / {}"])
            plain = f"max({dist}, {dist})"
            dist, plain = score.format(dist), score.format(plain)
            where = rng.choice(["", "", " WHERE cat < 5", " WHERE cat = 3", " WHERE id BETWEEN 10 AND 120",
                                " WHERE id IN (3, 5, 70, 71, 72, 200)", " WHERE id > 50 AND cat <> 2",
                                " WHERE e IS NOT NULL", " WHERE e IS NOT NULL AND cat < 7", " WHERE e IS NOT NULL AND id <> 5", " WHERE cat = '3'", " WHERE cat >= 4.5",
                                " WHERE cat < 'x'", " WHERE 3 < cat AND cat <= '7'", " WHERE cat BETWEEN 2 AND 6",
                                " WHERE rowid < 100 AND cat != 1.0"])
            k = rng.choice([0, 1, 3, 10, 50, 1000])
            off = rng.choice(["", "", " OFFSET 2"])
            desc = rng.choice(["", "", "", "", " DESC", " DESC", " NULLS LAST", " DESC NULLS FIRST"])
            more = rng.choice(["", "", ", id DESC", ", cat"])
            if rng.random() < 0.3:
                q1 = f"SELECT id, {dist} AS dd FROM t{where} ORDER BY dd{desc}{more} LIMIT {k}{off};"
                q2 = f"SELECT id, {dist} AS dd FROM t{where} ORDER BY {plain}{desc}{more} LIMIT {k}{off};"
            else:
                q1 = f"SELECT id, cat FROM t{where} ORDER BY {dist}{desc}{more} LIMIT {k}{off};"
                q2 = f"SELECT id, cat FROM t{where} ORDER BY {plain}{desc}{more} LIMIT {k}{off};"
            if rng.random() < 0.35: # a distance under (over) a number in WHERE
                other = plain2 = f"vec_distance_l2('{rng.choice(pool)}', e)"
                plain2 = f"max({other}, {other})"
                if rng.random() < 0.7:
                    other, plain2 = dist, plain
                num = rng.choice(["0.3", "0.8", "1", "1.4", "2", "3", "0", "-1", "NULL", "'x'"])
                cap = lambda x: rng2.choice([f"{x} < {num}", f"{x} <= {num}", f"{num} > {x}", f"{num} >= {x}", f"{x} > {num}", f"{x} BETWEEN 0 AND {num}"])
                rng2 = random.Random(rng.random())
                keep = rng2.getstate()
                c1 = cap(other)
                rng2.setstate(keep)
                c2 = cap(plain2)
                w1, w2 = (where + " AND " + c for c in (c1, c2)) if where else (" WHERE " + c for c in (c1, c2))
                k2 = rng.random()
                if k2 < 0.5:
                    q1, q2 = q1.replace(f"FROM t{where} ORDER", f"FROM t{w1} ORDER"), q2.replace(f"FROM t{where} ORDER", f"FROM t{w2} ORDER")
                elif k2 < 0.7:
                    q1, q2 = (f"SELECT count(*), min(id), max({x}) AS m FROM t{w};" for x, w in ((dist, w1), (f"{plain}", w2)))
                elif k2 < 0.85:
                    q1, q2 = (f"SELECT id, {dist} AS dd FROM t{w} ORDER BY {o};" for w, o in ((w1, "id"), (w2, "id")))
                else:
                    q1, q2 = (f"SELECT id, dd FROM (SELECT id, cat, {dist} AS dd FROM t) WHERE {c} ORDER BY {o}{more} LIMIT {k}{off};"
                              for c, o in (("dd < 1.2", "dd"), ("max(dd, dd) < 1.2", "max(dd, dd)")))
            qs.append((q1, q2))
        sql = setup + [q for pair in qs for q in pair]
        out = subprocess.run([a.bin, "--json"], input="\n".join(sql) + "\n", capture_output=True,
                             text=True).stdout.splitlines()[len(setup):]
        for i, (q1, q2) in enumerate(qs):
            if q2 == "SELECT 0;":
                continue
            total += 1
            o1, o2 = out[2 * i], out[2 * i + 1]
            if '"error"' in o1 and '"error"' in o2:
                o1 = o1[:o1.find('"line"')]  # same error (positions differ by the + 0)
                o2 = o2[:o2.find('"line"')]
            if o1 != o2:
                bad += 1
                if bad <= 5:
                    print("DIFF", q1, "\n  ", o1[:300], "\n  ", o2[:300])
    print(f"{total} queries, {bad} differ")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
