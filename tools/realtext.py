#!/usr/bin/env python3
"""How often minidb's real -> text conversion (CAST(x AS TEXT), x || '',
quote(x)) equals sqlite3's, over several classes of values: quotients of
small integers, products and sums of short decimals, averages, random
magnitudes, extremes. SQLite 3.52+ prints 15 significant digits when they
read back as the same double, else 17 (docs floatingpoint.html); its own
digit generation and round-trip check make a few percent of random values
differ from any simple rule (see value.c format_real).

usage: tools/realtext.py [--bin ./minidb] [--n 2000] [--seed 1] [--show 5]"""
import argparse
import json
import random
import sqlite3
import struct
import subprocess


def classes(rng):
    return {
        "a/b": lambda: rng.randint(1, 1000) / rng.randint(1, 100),
        "x.yy*z.ww": lambda: round(rng.uniform(0, 100), 2) * round(rng.uniform(0, 10), 2),
        "sum 0.1s": lambda: sum(round(rng.uniform(0, 10), 1) for _ in range(rng.randint(2, 6))),
        "avg": lambda: sum(rng.randint(0, 100) for _ in range(7)) / 7,
        "random": lambda: rng.random() * 10 ** rng.randint(-8, 25),
        "bits": lambda: struct.unpack("<d", struct.pack("<Q", rng.getrandbits(63)))[0],
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    db = sqlite3.connect(":memory:")
    for name, gen in classes(rng).items():
        vals = []
        while len(vals) < a.n:
            v = gen()
            if v == v and abs(v) != float("inf"):
                vals.append(v * (-1 if rng.random() < 0.2 else 1))
        sql = "".join("SELECT CAST(%s AS TEXT);\n" % repr(v) for v in vals)
        out = subprocess.run([a.bin, "--json"], input=sql, capture_output=True, text=True).stdout.splitlines()
        same, shown = 0, 0
        for v, line in zip(vals, out):
            want = db.execute("SELECT CAST(? AS TEXT)", (v,)).fetchone()[0]
            got = json.loads(line)["rows"][0][0]
            if got == want:
                same += 1
            elif shown < a.show:
                shown += 1
                print(f"  {name}: {v!r}: minidb {got}, sqlite {want}")
        print(f"{name:10s} {same}/{len(vals)} equal ({100.0 * same / len(vals):.1f}%)")


if __name__ == "__main__":
    main()
