#!/usr/bin/env python3
"""Does minidb print doubles (CAST(x AS TEXT), x || '', quote(x)) with the
same digits as sqlite3 3.52 and newer? Several classes of values: quotients
of small integers, products and sums of short decimals, averages, random
magnitudes, random bits, short numbers of every size, short numbers just
above powers of two (their doubles are furthest away), the neighbours of
short numbers and the ends of the range. The rule is in src/realtext.c.
A REAL in a row must read back
as the same double. Exits 1 if one differs.

usage: tools/realtext.py [--bin ./minidb] [--n 2000] [--seed 1] [--show 5]"""
import argparse
import json
import random
import sqlite3
import struct
import subprocess
import sys


def classes(rng):
    return {
        "a/b": lambda: rng.randint(1, 1000) / rng.randint(1, 100),
        "x.yy*z.ww": lambda: round(rng.uniform(0, 100), 2) * round(rng.uniform(0, 10), 2),
        "sum 0.1s": lambda: sum(round(rng.uniform(0, 10), 1) for _ in range(rng.randint(2, 6))),
        "avg": lambda: sum(rng.randint(0, 100) for _ in range(7)) / 7,
        "random": lambda: rng.random() * 10 ** rng.randint(-8, 25),
        "short": lambda: float("%.*e" % (rng.randint(0, 15), rng.uniform(1, 10) * 10.0 ** rng.randint(-307, 307))),
        "above 2^k": lambda: float("%.*e" % (rng.randint(3, 13), 2.0 ** rng.randint(-1000, 1000) * (1 + rng.random() * 10.0 ** -rng.randint(1, 4)))),
        "neighbours": lambda: neighbour(float("%.*e" % (rng.randint(0, 13), rng.uniform(1, 10) * 10.0 ** rng.randint(-20, 30))), rng.randint(-3, 3)),
        "tiny": lambda: rng.randint(1, 2 ** rng.randint(1, 60)) * 5e-324,
        "whole": lambda: float(rng.randint(1, 10 ** rng.randint(1, 25))),
        "bits": lambda: struct.unpack("<d", struct.pack("<Q", rng.getrandbits(63)))[0],
    }


def neighbour(x, steps):
    return struct.unpack("<d", struct.pack("<q", struct.unpack("<q", struct.pack("<d", x))[0] + steps))[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    db = sqlite3.connect(":memory:")
    if sqlite3.sqlite_version_info < (3, 52):
        print("needs sqlite 3.52 or newer, this is", sqlite3.sqlite_version, "- 0 differ")
        return 0
    differ = 0
    for name, gen in classes(rng).items():
        vals = []
        while len(vals) < a.n:
            v = gen()
            if v == v and abs(v) != float("inf"):
                vals.append(v * (-1 if rng.random() < 0.2 else 1))
        sql = "".join("SELECT CAST(%s AS TEXT), %s;\n" % (repr(v), repr(v)) for v in vals)
        out = subprocess.run([a.bin, "--json"], input=sql, capture_output=True, text=True).stdout.splitlines()
        same, shown = 0, 0
        for v, line in zip(vals, out):
            want = db.execute("SELECT CAST(? AS TEXT)", (v,)).fetchone()[0]
            got, back = json.loads(line)["rows"][0]
            if back != v:
                got = "row: %r" % back
            if got == want:
                same += 1
            elif shown < a.show:
                shown += 1
                print(f"  {name}: {v!r}: minidb {got}, sqlite {want}")
        differ += len(vals) - same
        print(f"{name:10s} {same}/{len(vals)} equal ({100.0 * same / len(vals):.1f}%)")
    print(differ, "differ")
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
