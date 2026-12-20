#!/usr/bin/env python3
"""String and scalar functions (substr, instr, trim, replace, hex, quote,
round, min/max, ...) on edge arguments: non-ASCII text, blobs, empty
strings, huge and negative integers, with || and typeof(), against
sqlite3. usage: python3 tools/probe_strings.py [BIN]"""
import random, sqlite3, subprocess, json, sys
r = random.Random(17)
lits = ["'abc'", "'ÄÖü'", "'日本語'", "'a\u0301'", "''", "' x '", "'xXx'", "X'00ff'", "X''", "X'616263'", "NULL", "1", "-1", "0", "2", "3", "-3", "100", "1.5", "'2'", "'b'", "'%'", "'_'", "'ß'", "'İ'", "'ﬃ'", "'a''b'", "9223372036854775807", "-9223372036854775808", "1e30"]
funcs = {"substr": (2, 3), "substring": (2, 3), "instr": (2, 2), "length": (1, 1), "upper": (1, 1), "lower": (1, 1), "trim": (1, 2), "ltrim": (1, 2), "rtrim": (1, 2), "replace": (3, 3), "hex": (1, 1), "quote": (1, 1), "typeof": (1, 1), "round": (1, 2), "abs": (1, 1), "coalesce": (2, 3), "nullif": (2, 2), "ifnull": (2, 2), "iif": (3, 3), "min": (2, 3), "max": (2, 3)}
exprs = []
for _ in range(5000):
    f = r.choice(list(funcs)); lo, hi = funcs[f]
    args = [r.choice(lits) for _ in range(r.randint(lo, hi))]
    e = f"{f}({', '.join(args)})"
    if r.random() < 0.3: e = f"{e} || {r.choice(lits)}"
    if r.random() < 0.2: e = f"typeof({e})"
    exprs.append(e)
binp = sys.argv[1] if len(sys.argv) > 1 else "./minidb"
out = subprocess.run([binp, "--json"], input="".join(f"SELECT {e};\n" for e in exprs).encode("utf-8"), capture_output=True).stdout.decode("utf-8", "replace").splitlines()
c = sqlite3.connect(":memory:")
c.text_factory = lambda b: b.decode("utf-8", "replace")
def norm(v):
    if isinstance(v, bytes): return {"blob": v.hex()}
    if isinstance(v, float): return "%.12e" % (v + 0.0)
    return v
bad = 0
for e, line in zip(exprs, out):
    try: ref = norm(c.execute("SELECT " + e).fetchone()[0]); rok = True
    except Exception as ex: ref, rok = str(ex), False
    d = json.loads(line)
    got = norm(d["rows"][0][0]) if d["ok"] else d["error"]["message"]
    if d["ok"] != rok or (rok and got != ref):
        bad += 1
        if bad < 15: print(e, "| ref", repr(ref)[:60], "| got", repr(got)[:60])
print(len(exprs), "exprs", bad, "bad")
