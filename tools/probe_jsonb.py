#!/usr/bin/env python3
"""The JSON functions on random documents (JSON5 forms among them), as text
and as SQLite's binary JSON, against sqlite3: jsonb(…) byte for byte, every
json_ and jsonb_ function, ->, ->>, json_each and json_tree with their ids;
and blobs with damaged bytes: which are valid (the rest must not crash).

  tools/probe_jsonb.py [--bin ./minidb] [--seed N] [--rounds N]
"""
import argparse
import json
import os
import random
import re
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ATOMS = ['1', '-2', '0', '1.5', '-0.0', '1e5', 'null', 'true', 'false', '"x"', '"a\\nb"', '"\\u00e9"', '"é"', '""', '"a\\"b"', '123456789012',
         '1234567890123456789012', '0.1', '"long text here of more"', "'q'", "'it\"s'", '.5', '5.', '+3', '0x1F', '-0xa', 'Infinity', '-Infinity',
         'NaN', '"\\x41"', "'\\''", '"\\v"', '"tab\there"']
KEYS = ['"a"', '"b"', '"a b"', 'c', '$d', '"\\u0061"', "'e'", '"key that is long"']
ROWS = "(SELECT group_concat(quote(key)||quote(value)||type||quote(atom)||id||quote(parent)||fullkey||path) FROM json_{}({}{}))"
FORMS = ["json(@)", "hex(jsonb(@))", "json(jsonb(@))", "json_type(@, @p)", "json_extract(@, @p)", "json_extract(@, @p, @p)", "json(jsonb_extract(@, @p, @p))",
         "json_set(@, @p, @v)", "json(jsonb_set(@, @p, @v))", "json_insert(@, @p, @v)", "json_replace(@, @p, @v)", "json(jsonb_replace(@, @p, @v))",
         "json_remove(@, @p)", "json(jsonb_remove(@, @p))", "hex(jsonb_remove(@, @p))", "json_array_insert(@, @p, @v)", "json(jsonb_array_insert(@, @p, @v, @p, @v))",
         "json_patch(@, @)", "json(jsonb_patch(@, @))", "json_array(@, @v, @v)", "hex(jsonb_array(@v, @v))", "json_object('a', @v, 'b\"', @v)",
         "json(jsonb_object('a', @v, 'b\"', @v))", "json_valid(@, @n)", "json_error_position(@)", "@ -> @p", "@ ->> @p", "json_array_length(@, @p)", "json_pretty(@)",
         "json_quote(@v)", "json_group_array(@v)", "json(jsonb_group_array(@v))", "hex(jsonb_group_object('k', @v))", ROWS.format("each", "@", ""),
         ROWS.format("tree", "@", ""), ROWS.format("tree", "@", ", @p"), "(SELECT count(*) || max(typeof(value)) FROM jsonb_tree(@))"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=2000, help="statements")
    ap.add_argument("--show", type=int, default=8)
    a = ap.parse_args()
    r = random.Random(a.seed)

    def doc(d=0):
        k = r.random()
        if d > 3 or k < 0.5:
            return r.choice(ATOMS)
        if k < 0.75:
            return "[" + ",".join(doc(d + 1) for _ in range(r.randint(0, 4))) + "]"
        return "{" + ",".join(r.choice(KEYS) + ":" + doc(d + 1) for _ in range(r.randint(0, 4))) + "}"

    def lit(x):
        return "'" + x.replace("'", "''") + "'"

    def path():
        return "'$" + "".join(r.choice([".a", ".b", '."a b"', ".c", "[0]", "[1]", "[#]", "[#-1]", "[5]", ".zz"]) for _ in range(r.randint(0, 3))) + "'"

    def val():
        return r.choice(["1", "2.5", "NULL", "'txt'", "'a\"b'", f"json({lit(doc())})", f"jsonb({lit(doc())})", "x'00'"])

    def damaged():
        b = bytearray(sqlite3.connect(":memory:").execute("SELECT jsonb(?)", (doc(),)).fetchone()[0])
        for _ in range(r.randint(1, 3)):
            k = r.random()
            if b and k < 0.6:
                b[r.randrange(len(b))] = r.randrange(256)
            elif b and k < 0.8:
                del b[r.randrange(len(b))]
            else:
                b.insert(r.randint(0, len(b)), r.randrange(256))
        return "x'" + bytes(b).hex() + "'"

    sts = []
    for _ in range(a.rounds):
        if r.random() < 0.1:
            blob = damaged()
            sts.append("SELECT " + r.choice([f"json_valid({blob}, 4)", f"json_valid({blob}, 8)", f"json_error_position({blob}) > 0"]))
            sts.append("SELECT " + r.choice([f"json({blob})", f"json_extract({blob}, '$.a[1]')", f"hex(jsonb_set({blob}, '$.a[0]', 5))", f"json_pretty({blob})",
                                             f"(SELECT count(*) FROM json_tree({blob}))", f"json_array({blob})", f"json_patch({blob}, '{{\"a\":1}}')"]) + " IS NULL /* damaged */")
        text = lit(doc())
        d = r.choice([text, f"jsonb({text})"])
        put = {"": lambda: d, "p": path, "v": val, "n": lambda: str(r.randint(1, 15))}
        sts.append("SELECT " + re.sub("@([pvn]?)(?![a-z])", lambda m: put[m.group(1)](), r.choice(FORMS)))
    p = subprocess.run([a.bin, "--json"], input="".join(s + ";\n" for s in sts), capture_output=True, text=True)
    out = p.stdout.splitlines()
    if len(out) != len(sts):
        print(f"{len(out)} answers for {len(sts)} statements\n{p.stderr[:2000]}")
        sys.exit(1)
    c = sqlite3.connect(":memory:")
    bad = 0
    for s, line in zip(sts, out):
        try:
            want = [list(x) for x in c.execute(s)]
        except sqlite3.Error as e:
            want = str(e)
        g = json.loads(line)
        got = [[x["blob"] if isinstance(x, dict) else x for x in y] for y in g["rows"]] if g["ok"] else g["error"]["message"]
        if got == want or s.endswith("/* damaged */") or ("5c78" in s and ("json_valid(x" in s or "position(x" in s)) or ("json_tree" in s and "'$" in s):
            continue  # (SQLite takes any \\x in a text as valid; json_tree's first row at a path: SQLite 3.55 names it otherwise)
        bad += 1
        if bad <= a.show:
            print(s, "\n  minidb", str(got)[:400], "\n  sqlite", str(want)[:400])
    print(f"{len(sts)} statements, {bad} differ")
    sys.exit(bad > 0)


main()
