#!/usr/bin/env python3
"""INSERT literal differential: random VALUES rows (integers of every size,
signs with spaces, reals, exponents, strings with quotes, NULL/TRUE/FALSE
in any case, hex, blobs, expressions, comments, malformed numbers) run
through two minidb binaries; every answer (rows, errors and their
positions) must be identical. For changes to the INSERT parsing paths.
usage: tools/insdiff.py OLD_BIN NEW_BIN [SEED]"""
import random, subprocess, sys
r = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 1)
old, new = sys.argv[1], sys.argv[2]
def lit():
    k = r.randint(0, 22)
    ws = lambda: r.choice(["", "", " ", "  ", "\t", "\n", " \r\n "])
    if k == 0: return str(r.randint(0, 10**r.randint(1, 20)))
    if k == 1: return "-" + ws() + str(r.randint(0, 10**r.randint(1, 19)))
    if k == 2: return r.choice(["9223372036854775807", "9223372036854775808", "-9223372036854775808", "-9223372036854775809",
                                "18446744073709551616", "000000000000000000123", "0", "-0", "00", "123456789012345678", "1234567890123456789"])
    if k == 3: return repr(r.uniform(-1e6, 1e6))
    if k == 4: return r.choice(["1.", ".5", "1e5", "1E-5", "1e+300", "1e400", "-1e400", "1.5e", "1e", "2.5.3", "0.0", "-0.0", "1_000", "12abc", "1e5x"])
    if k == 5: return "'" + "".join(r.choice(["a", "b", "''", " ", "é", ",", ")", ";", "--", "/*"]) for _ in range(r.randint(0, 6))) + "'"
    if k == 6: return r.choice(["NULL", "null", "Null", "TRUE", "true", "False", "FALSE", "nul", "NULLX", "trueish"])
    if k == 7: return r.choice(["0x1F", "0X10", "-0x7FFFFFFFFFFFFFFF", "0x8000000000000000", "0x", "X'0aff'", "x'00'", "X'0'"])
    if k == 8: return r.choice(["1 + 2", "-(-3)", "+5", "abs(-2)", "'a' || 'b'", "(1)", "CAST(1 AS TEXT)", "?"])
    if k == 9: return r.choice(["/* c */ 1", "1 /* c */", "-- c\n 2", "1 -- c\n"])
    if k == 10: return ws() + str(r.randint(-100, 100)) + ws()
    if k == 11: return "- " + repr(r.uniform(0, 100))
    if k == 12: return "-" + r.choice(["'a'", "NULL", "TRUE", "x'00'", "-1", "--1"])
    return str(r.randint(-1000, 1000))
stmts = ["CREATE TABLE t (a, b INTEGER, c TEXT, d REAL);"]
for _ in range(400):
    rows = []
    for _ in range(r.randint(1, 4)):
        nv = 4 if r.random() < 0.9 else r.randint(0, 5)
        rows.append("(" + ",".join(lit() for _ in range(nv)) + r.choice(["", " ", "\n"]) + ")")
    stmts.append("INSERT INTO t VALUES " + r.choice([", ", ",", " ,\n"]).join(rows) + r.choice([";", " ;", ";\n"]))
stmts.append("SELECT a, typeof(a), b, typeof(b), c, typeof(c), d, typeof(d) FROM t;")
src = "\n".join(stmts) + "\n"
o1 = subprocess.run([old, "--json"], input=src, capture_output=True, text=True).stdout
o2 = subprocess.run([new, "--json"], input=src, capture_output=True, text=True).stdout
l1, l2 = o1.splitlines(), o2.splitlines()
bad = sum(1 for a, b in zip(l1, l2) if a != b) + abs(len(l1) - len(l2))
for i, (a, b) in enumerate(zip(l1, l2)):
    if a != b:
        print("DIFF", stmts[i][:300]); print("  old", a[:300]); print("  new", b[:300]); break
print(len(stmts), "statements", bad, "differ")
