#!/usr/bin/env python3
"""A vector's text read four numbers at a time (area vector_parse, method blocks,
src/vecblocks.c) must give what reading it one number after the other gives (method
numbers): the same statements are run with MINIDB_VECTOR_PARSE=blocks and =numbers and
every answer must be the same, errors and their texts too.

The texts are lists of numbers in many forms (nine digits as a client prints floats,
whole numbers, many digits, exponents, with and without blanks), long and short, with
what does not belong now and then (a letter, two dots, a doubled or missing comma, a
bracket too many, a sign alone, other spaces); each is read as `vector('…')`, printed
again with vec_to_json and measured with vec_dims, alone and as a row of an INSERT.
On a processor without the instructions both ways are the same code, and nothing can
differ.

usage: tools/probe_vec_parse.py [--bin ./minidb] [--rounds 300] [--seed 1]
Exit 1 if any answer differs. Last line: "N statements, M differ"."""
import argparse
import os
import random
import subprocess
import sys


def number(rng, kind):
    x = rng.gauss(0, 1) * rng.choice([0.05, 0.05, 0.05, 1e-5, 1e6, 1e-3, 1.0])
    if kind == 0:
        return "%.9g" % x
    if kind == 1:
        return "%d" % int(x * 1000)
    if kind == 2:
        return "%.17g" % x
    if kind == 3:
        return "%.*f" % (rng.randint(0, 15), x)
    if kind == 4:
        return "%g" % x
    return rng.choice(["0", "-0", ".5", "5.", "-.25", "0.", "00.5", "1e3", "1E-3", "+1", "9007199254740993", "123456789012345678",
                       "0.000000000000001", "1234567.12345678", "0000000000000000", "-0.0000000000"])


def text(rng):
    d = rng.choice([1, 2, 3, 8, 16, 32, 64, 100, 384, 384, 700, 1500])
    kind = rng.randrange(6)
    sep = rng.choice([",", ",", ",", ", ", " , ", ",  ", ",\t", ",\n"])
    parts = [number(rng, kind if rng.random() < 0.97 else rng.randrange(6)) for _ in range(d)]
    s = "[" + sep.join(parts) + "]"
    if rng.random() < 0.15:  # something that does not belong
        at = rng.randrange(len(s) + 1)
        s = s[:at] + rng.choice(["x", ".", ",", "]", "[", "-", " ", "e", "+", "\t", "1e", "--", ",,", "nan", "''"]) + s[at:]
    if rng.random() < 0.1:
        s = rng.choice([" ", "\n", "  "]) + s + rng.choice(["", " ", " \n"])
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=300)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    stmts = ["CREATE TABLE t (id INTEGER PRIMARY KEY, v VECTOR);"]
    for i in range(a.rounds):
        s = text(rng).replace("'", "''")
        stmts.append("SELECT vec_dims(vector('%s')), vec_to_json(vector('%s'));" % (s, s))
        if i % 3 == 0:
            s2 = text(rng).replace("'", "''")
            stmts.append("INSERT INTO t (v) VALUES ('%s'), (vector('%s'));" % (s, s2))
    stmts.append("SELECT id, vec_dims(v), vec_to_json(v) FROM t ORDER BY id;")
    script = "\n".join(stmts) + "\n"
    out = {}
    for method in ("blocks", "numbers"):
        p = subprocess.run([a.bin, "--json"], input=script, env=dict(os.environ, MINIDB_VECTOR_PARSE=method), capture_output=True, text=True)
        out[method] = p.stdout.splitlines()
        if p.returncode not in (0, 1) or len(out[method]) != len(stmts):
            print("%s: exit code %d, %d answers for %d statements: %s" % (method, p.returncode, len(out[method]), len(stmts), p.stderr[-300:]))
            print("%d statements, %d differ" % (len(stmts), len(stmts)))
            sys.exit(1)
    bad = 0
    for i, (x, y) in enumerate(zip(out["blocks"], out["numbers"])):
        if x != y:
            bad += 1
            if bad <= 5:
                print("differs: %s" % (stmts[i][:70] + " … " + stmts[i][-50:] if len(stmts[i]) > 130 else stmts[i]))
                print("  blocks:  %s" % x[:200])
                print("  numbers: %s" % y[:200])
    ok = sum(1 for x in out["blocks"] if x.startswith('{"ok": true'))
    print("%d statements (%d without an error), %d differ" % (len(stmts), ok, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
