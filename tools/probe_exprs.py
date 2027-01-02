#!/usr/bin/env python3
"""Random expressions over every scalar function and operator, with literals
and with the columns of a table of mixed types, on odd values: numbers at the
ends of their range (-0.0 is written as 0.0 here), texts that look like numbers, blobs, NULLs, zero bytes,
characters of several bytes. Compared with what two versions of SQLite agree
on (tools/two_sqlites.py), values bit for bit.
usage: python3 tools/probe_exprs.py [--bin BIN] [--seed N] [--n N] [--depth N] [--only NAME]"""
import argparse, os, random, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import two_sqlites

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--n", type=int, default=4000)
ap.add_argument("--depth", type=int, default=2)
ap.add_argument("--only", help="expressions with this in them")
ap.add_argument("--show", type=int, default=12)
opt = ap.parse_args()
r = random.Random(opt.seed)

INTS = ["0", "1", "-1", "2", "3", "7", "10", "-3", "255", "65536", "2147483648", "9223372036854775807", "-9223372036854775808", "9007199254740993", "-9007199254740993", "4611686018427387904", "0x10", "0xffffffffffffffff"]
REALS = ["0.0", "-0.0", "0.5", "1.5", "-1.5", "2.5", "3.0", "0.1", "1e3", "1e15", "1e16", "1e18", "9.3e18", "-9.3e18", "1e19", "1e100", "-1e100", "1e308", "5e-324", "1e-7", "123456.789", "9223372036854775807.0", "0.30000000000000004", "2.675", "1e999", "-1e999"]
TEXTS = ["''", "'abc'", "'ABC'", "'aBc'", "'a'", "'b'", "' a '", "'12'", "'-7'", "'+3'", "' 12 '", "'12abc'", "'1.5'", "'1.5e3x'", "'1e3'", "'.5'", "'5.'", "'0x10'", "'-'", "'e5'", "'9223372036854775808'", "'1e400'", "'inf'", "'nan'", "'%'", "'a%'", "'_b_'", "'*'", "'[a-c]*'", "'a?c'", "'ä'", "'Äb'", "'日本語'", "'😀x'", "'x''y'", "'a\"b'", "'\\'", "'true'", "'null'", "char(0)", "'a'||char(0)||'b'", "'{\"a\":1}'", "'[1,2]'", "' '", "'-0'", "'1 2'", "'AbC dEf'", "'%d|%s'", "'%05.2f'", "'%-6s|'"]
BLOBS = ["x''", "x'00'", "x'6162'", "x'616263'", "x'ff'", "x'c3a4'", "x'3132'", "x'313200'", "x'e697a5'"]
LITS = [INTS, INTS, REALS, TEXTS, TEXTS, BLOBS, ["NULL"], ["TRUE", "FALSE"]]
COLS = ["a", "b", "c", "d", "e", "f"]
FUNCS = {"abs": (1, 1), "char": (0, 3), "coalesce": (2, 4), "concat": (1, 4), "concat_ws": (2, 4), "format": (1, 4), "printf": (1, 4), "glob": (2, 2), "hex": (1, 1), "ifnull": (2, 2), "iif": (3, 3), "instr": (2, 2), "length": (1, 1), "like": (2, 3), "likely": (1, 1), "unlikely": (1, 1), "lower": (1, 1), "upper": (1, 1), "ltrim": (1, 2), "rtrim": (1, 2), "trim": (1, 2), "max": (2, 4), "min": (2, 4), "nullif": (2, 2), "octet_length": (1, 1), "quote": (1, 1), "replace": (3, 3), "round": (1, 2), "sign": (1, 1), "substr": (2, 3), "substring": (2, 3), "typeof": (1, 1), "unhex": (1, 2), "unicode": (1, 1), "zeroblob": (1, 1),
         "ceil": (1, 1), "ceiling": (1, 1), "floor": (1, 1), "trunc": (1, 1), "exp": (1, 1), "ln": (1, 1), "log": (1, 1), "log10": (1, 1), "log2": (1, 1), "mod": (2, 2), "pow": (2, 2), "power": (2, 2), "pi": (0, 0), "radians": (1, 1), "degrees": (1, 1), "sqrt": (1, 1), "sin": (1, 1), "cos": (1, 1), "tan": (1, 1), "asin": (1, 1), "acos": (1, 1), "atan": (1, 1), "atan2": (2, 2), "sinh": (1, 1), "cosh": (1, 1), "tanh": (1, 1), "asinh": (1, 1), "acosh": (1, 1), "atanh": (1, 1)}
NAMES = list(FUNCS)
BINARY = ["+", "-", "*", "/", "%", "||", "&", "|", "<<", ">>", "<", "<=", ">", ">=", "=", "==", "<>", "!=", "IS", "IS NOT", "IS DISTINCT FROM", "IS NOT DISTINCT FROM", "AND", "OR"]
TYPES = ["INTEGER", "REAL", "TEXT", "NUMERIC", "BLOB", "INT", "VARCHAR(10)", "DECIMAL(10,2)", "BOOLEAN", "FLOATING POINT", "CHARINT"]


def leaf(cols):
    if cols and r.random() < 0.6: return r.choice(COLS)
    return r.choice(r.choice(LITS))


def expr(d, cols):
    if d == 0 or r.random() < 0.1: return leaf(cols)
    x = lambda: expr(d - 1 if r.random() < 0.6 else 0, cols)
    k = r.random()
    if k < 0.45:
        f = r.choice(NAMES)
        lo, hi = FUNCS[f]
        args = [x() for _ in range(r.randint(lo, hi))]
        if f in ("format", "printf") and r.random() < 0.8: args[0] = "'" + "".join(r.choice(["%", "%"]) + r.choice(["", "", "-", "+", " ", "0", "#", ",", "!"]) + r.choice(["", "", "5", "12"]) + r.choice(["", "", ".0", ".3", ".10"]) + r.choice("dfegsxXuoicqQw%zlG") + r.choice(["", "|", " "]) for _ in range(r.randint(1, 3))) + "'"
        if f in ("substr", "substring"):
            args[1] = r.choice(["0", "1", "2", "3", "-1", "-2", "-5", "1.9", "'2'", "'x'", "x''", "NULL", "100", "-100", "length(%s)" % args[0], "-length(%s)" % args[0]])  # (huge ones: versions between the two differ from both)
            if len(args) > 2: args[2] = r.choice(["0", "1", "2", "3", "-1", "-2", "-4", "2.9", "'1'", "NULL", "100", "x'31'"])
        if f == "zeroblob": args = [r.choice(["0", "1", "-1", "'2'", "2.9", "NULL"])]
        return "%s(%s)" % (f, ", ".join(args))
    if k < 0.75:
        a, op, b = x(), r.choice(BINARY), x()
        s = "(%s %s %s)" % (a, op, b)
        return s
    if k < 0.8: return "%s(%s)" % (r.choice(["-", "+", "~", "NOT "]), x())
    if k < 0.87: return "CAST(%s AS %s)" % (x(), r.choice(TYPES))
    if k < 0.9: return "(%s %sBETWEEN %s AND %s)" % (x(), r.choice(["", "NOT "]), x(), x())
    if k < 0.93: return "(%s %sIN (%s))" % (x(), r.choice(["", "NOT "]), ", ".join(x() for _ in range(r.randint(0, 4))))
    if k < 0.95: return "(%s %s%s %s%s)" % (x(), r.choice(["", "NOT "]), r.choice(["LIKE", "GLOB"]), x(), "")
    if k < 0.97: return "CASE %s %sEND" % (" ".join("WHEN %s THEN %s" % (x(), x()) for _ in range(r.randint(1, 2))), "ELSE %s " % x() if r.random() < 0.7 else "")
    if k < 0.98: return "CASE %s WHEN %s THEN %s ELSE %s END" % (x(), x(), x(), x())
    if k < 0.99: return "(%s %s)" % (x(), r.choice(["ISNULL", "NOTNULL", "IS TRUE", "IS NOT TRUE", "IS FALSE", "IS NOT FALSE"]))
    return "(%s COLLATE %s %s %s)" % (x(), r.choice(["NOCASE", "RTRIM", "BINARY"]), r.choice(["=", "<", "IS", ">="]), x())


rows = []
flat = sorted({v for kind in LITS for v in kind if v != "x''"})  # (in the table: what both versions write alike, so that no sum or count over its rows is the same by chance)
alike = {v for v, (new, old) in zip(flat, two_sqlites.both(["SELECT CAST(%s AS TEXT)" % v for v in flat])) if new == old}
kept = [[v for v in kind if v in alike] for kind in LITS]
for i in range(12):
    vals = [r.choice(r.choice(kept)) for _ in COLS]
    rows.append("(%s)" % ", ".join(vals))
stmts = ["CREATE TABLE t(a INTEGER, b TEXT, c REAL, d, e NUMERIC, f TEXT COLLATE NOCASE)"] + ["INSERT INTO t VALUES " + v for v in rows]
first = len(stmts)
while len(stmts) < first + opt.n:
    cols = r.random() < 0.4
    e = expr(r.randint(1, opt.depth), cols)
    if opt.only and opt.only not in e: continue
    k = r.random()
    if not cols: s = "SELECT %s, typeof(%s)" % (e, e) if k < 0.5 else "SELECT " + e
    elif k < 0.5: s = "SELECT %s FROM t ORDER BY rowid" % e
    elif k < 0.8: s = "SELECT rowid FROM t WHERE %s ORDER BY rowid" % e
    elif k < 0.9: s = "SELECT count(*), sum(rowid) FROM t WHERE NOT %s" % e
    else: s = "SELECT typeof(%s), count(*) FROM t GROUP BY 1 ORDER BY 1" % e
    stmts.append(s)
ZERO = re.compile(r"char\(|00'|x'")
zero = ZERO.search(" ".join(stmts))


def known(s, new):
    if ("ESCAPE" in new or "overflow" in new) and re.search(r"AND|OR|IN|CASE|coalesce|if", s): return True  # (computed there though nobody needs it)
    if re.search(r"%[^%|]*\.0[eEgG]", s): return True  # (1500.0 as 1e+03 or 2e+03)
    if "'inf'" in s and "1e16" in s and "instr" in s: return True  # (3.55: 'inf' is a number, 3.45: 1e16 is 1.0e+16 as a text)
    if "'inf'" in s and re.search(r"GLOB|LIKE", s): return True  # (… and 3.45 finds no BLOB like anything)
    if re.search(r"replace\(|AS BLOB", s) and ("999" in s or ("FROM t" in s and any("999" in x for x in rows))): return True  # ('inf' is a number in 3.55)
    return bool(zero and re.search("like|glob", s, re.I) and ("FROM t" in s or ZERO.search(s)))  # (LIKE goes on behind a zero byte here)


sys.exit(two_sqlites.compare(opt.bin, stmts, known, opt.show) > 0)
