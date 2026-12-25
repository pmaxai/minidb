#!/usr/bin/env python3
"""printf() and format() with random formats (flags, widths, precisions, '*',
every letter) and arguments, compared with what two versions of SQLite agree
on (tools/two_sqlites.py).
usage: python3 tools/probe_printf.py [--bin BIN] [--seed N] [--n N]"""
import argparse, os, random, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import two_sqlites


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


def call(r):
    fmt = "".join(spec(r) if r.random() < 0.7 else r.choice(["a", " ", "|", "-", "x", "ä"]) for _ in range(r.randint(1, 4)))
    args = [lit(r) for _ in range(r.randint(0, 5))]
    if "*" in fmt: args = ["17" if re.match(r"-?\d{5,}|1e", a) else a for a in args]  # (as a width: texts of megabytes)
    return "SELECT %s('%s'%s)" % (r.choice(["printf", "format"]), fmt, "".join(", " + a for a in args))


ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--n", type=int, default=10000)
opt = ap.parse_args()
r = random.Random(opt.seed)
sys.exit(two_sqlites.compare(opt.bin, [call(r) for _ in range(opt.n)], lambda s, new: re.search(r"\.([01]|\*)l*[eEgG]", s)) > 0)  # (one digit of 1500.0: 1 in the tests' version, 2 before and after it)
