#!/usr/bin/env python3
"""Differential test of printf()/format() and the stage 13 scalar functions
against Python's sqlite3 (SPEC hard rule 2: SQLite only as a reference
in tools). Random format strings (flags, width, precision, '*', types)
with random arguments; prints the differing expressions and a summary.

usage: tools/printfdiff.py [--bin ./minidb] [--n 3000] [--seed 1]
"""
import argparse
import json
import random
import sqlite3
import subprocess


def lit(r):
    k = r.random()
    if k < 0.18:
        return str(r.choice([0, 1, -1, 7, 42, 255, -42, 1234567, 9007199254740992, -9223372036854775808,
                             9223372036854775807, 1099511627776]))
    if k < 0.38:
        return repr(r.choice([0.0, -0.0, 0.5, 2.5, -2.5, 3.14159, 1e-7, 1.5e-07, 123456789.125, 1e20, -1e-20,
                              0.1, 0.004, -0.004, 9.995, 0.0005, 1e100, 2.0 ** 60, 99.5, 0.95, 1e15, 1e16, 1e17]))
    if k < 0.6:
        return "'" + r.choice(["", "abc", "O'Neil", "12abc", "日本語", "x\"y", "1.5e3", "  42", "-7.5x", "é"]).replace("'", "''") + "'"
    if k < 0.7:
        return "NULL"
    if k < 0.75:
        return "X'00ff'"
    return str(r.randint(-1000, 1000))


def spec(r):
    flags = "".join(r.choice("-+ 0#!,") for _ in range(r.choice([0, 0, 1, 1, 2])))
    width = r.choice(["", "", "5", "10", "1", "*", "02"])
    prec = r.choice(["", "", ".0", ".1", ".3", ".10", ".*", ".20"])
    length = r.choice(["", "", "", "l", "ll"])
    typ = r.choice("ddiuxXofeEgGcszqQwp%%n")
    return "%" + flags + width + prec + length + typ


def expr(r):
    k = r.random()
    if k < 0.8:
        fmt = "".join(spec(r) if r.random() < 0.6 else r.choice(["a", " ", "|", "-", "x"]) for _ in range(r.randint(1, 4)))
        args = [lit(r) for _ in range(r.randint(0, 5))]
        f = r.choice(["printf", "format"])
        return f"{f}('{fmt}'" + "".join(", " + a for a in args) + ")"
    fn = r.choice(["sqrt", "exp", "ln", "log", "log10", "log2", "floor", "ceil", "trunc", "sin", "cos", "tan",
                   "asin", "acos", "atan", "sinh", "cosh", "tanh", "asinh", "acosh", "atanh", "degrees",
                   "radians", "sign", "unicode", "octet_length", "char"])
    two = r.choice(["pow", "mod", "atan2", "log", "concat", "concat_ws"])
    if r.random() < 0.6:
        return f"{fn}({lit(r)})"
    return f"{two}({lit(r)}, {lit(r)})"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=3000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    r = random.Random(a.seed)
    exprs = [expr(r) for _ in range(a.n)]
    con = sqlite3.connect(":memory:")
    sql = "".join(f"SELECT {e};\n" for e in exprs)
    out = subprocess.run([a.bin, "--json"], input=sql.encode(), capture_output=True).stdout.decode("utf-8", "replace")
    lines = out.splitlines()
    differ = 0
    for e, line in zip(exprs, lines):
        try:
            want = con.execute("SELECT " + e).fetchone()[0]
            werr = None
        except Exception as ex:
            want, werr = None, str(ex)
        got = json.loads(line)
        if werr:
            if got.get("ok"):
                differ += 1
                print(f"DIFF {e}: sqlite error {werr}, minidb {got['rows'][0][0]!r}")
            continue
        if not got.get("ok"):
            differ += 1
            print(f"DIFF {e}: sqlite {want!r}, minidb error {got['error']['message']}")
            continue
        g = got["rows"][0][0]
        if isinstance(want, bytes):
            want = {"blob": want.hex()}
        same = g == want
        if not same and isinstance(want, float) and isinstance(g, (int, float)):
            same = abs(g - want) <= 1e-12 * max(1.0, abs(want))
        if not same:
            differ += 1
            print(f"DIFF {e}: sqlite {want!r}, minidb {g!r}")
    print(f"{len(exprs)} expressions, {differ} differ")


if __name__ == "__main__":
    main()
