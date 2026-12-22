#!/usr/bin/env python3
"""Differential test of the JSON functions against Python's sqlite3 (SPEC
hard rule 2): random documents (also JSON5 forms and broken ones), paths
and edits through json, json_valid, json_type, json_extract, ->, ->>,
json_array, json_object, json_array_length, json_patch, json_pretty, json_set/insert/replace/
remove, json_quote, json_each and json_tree (key, value, type, atom, id,
parent, fullkey, path), json_group_array/object.

usage: tools/jsondiff.py [--bin ./minidb] [--n 3000] [--seed 1]
"""
import argparse
import json
import random
import sqlite3
import subprocess

KEYS = ["a", "b", "x.y", "key with space", "A1", "1a", "", "n", "arr", "é", "x_y"]
DOCS5 = ["{a:1, b:0x1F, c:.5, d:+3, e:Infinity, f:NaN}", "['x\\'y', \"\\x41\", 5.]", "[1,2,]", "{\"a\":1,}",
         "/* c */ [1, // x\n 2]", "[1 2]", "{\"a\" 1}", "", "[", "nul", "\"a\tb\"", "[\"\\u00e9\\n\"]",
         "{\"a\":1,\"a\":2}", " 12 ", "1.50e+03", "-0", "[1e999]", "[-1e400]", "[123456789012345678901]"]


def rand_json(r, d=0):
    k = r.random()
    if d > 2 or k < 0.4:
        return r.choice([None, True, False, 0, 1, -7, 3.25, 1e20, 0.1, "s", "Straße", "x\"y", "a\\b", "tab\there",
                         "[1]", 12345678901234])
    if k < 0.7:
        return [rand_json(r, d + 1) for _ in range(r.randint(0, 3))]
    return {r.choice(KEYS): rand_json(r, d + 1) for _ in range(r.randint(0, 3))}


def sq(s):
    return "'" + s.replace("'", "''") + "'"


def rand_path(r):
    p = "$"
    for _ in range(r.randint(0, 3)):
        k = r.random()
        if k < 0.5:
            key = r.choice(KEYS)
            p += "." + (key if key.isalnum() and key else '"' + key + '"')
        elif k < 0.8:
            p += f"[{r.randint(0, 3)}]"
        else:
            p += r.choice(["[#]", "[#-1]", "[#-2]"])
    if r.random() < 0.03:
        p = r.choice(["a", "$.", "$[a]", "$x", "$[1"])
    return p


def rand_val(r):
    return r.choice(["1", "'txt'", "NULL", "2.5", "json('[1,2]')", "json_object('k', 1)", "'[1]'", "json_array()"])


def expr(r):
    doc = sq(json.dumps(rand_json(r), ensure_ascii=r.random() < 0.5)) if r.random() < 0.9 else sq(r.choice(DOCS5))
    k = r.randint(0, 16)
    p = sq(rand_path(r))
    if k == 15:
        doc2 = sq(json.dumps(rand_json(r))) if r.random() < 0.9 else sq(r.choice(DOCS5))
        return f"json_patch({doc}, {doc2})"
    if k == 16:
        return f"json_pretty({doc}{r.choice(['', ', NULL', ', ' + sq('  '), ', ' + sq(' x')])})"
    if k == 0:
        return f"json({doc})"
    if k == 1:
        return f"json_valid({doc}), json_valid({doc}, 2)"
    if k == 2:
        return f"json_type({doc}, {p})"
    if k == 3:
        return f"json_extract({doc}, {p})"
    if k == 4:
        return f"json_extract({doc}, {p}, {sq(rand_path(r))})"
    if k == 5:
        return f"{doc} -> {p}, {doc} ->> {p}"
    if k == 6:
        lab = r.choice(["'a'", "'b'", "0", "1", "-1", "'x.y'", "2"])
        return f"{doc} -> {lab}, {doc} ->> {lab}"
    if k == 7:
        return f"json_array({rand_val(r)}, {rand_val(r)}), json_object('a', {rand_val(r)}, 'b', {rand_val(r)})"
    if k == 8:
        return f"json_array_length({doc}, {p})"
    if k == 9:
        fn = r.choice(["json_set", "json_insert", "json_replace"])
        return f"{fn}({doc}, {p}, {rand_val(r)}, {sq(rand_path(r))}, {rand_val(r)})"
    if k == 10:
        return f"json_remove({doc}, {p}, {sq(rand_path(r))})"
    if k == 11:
        return f"json_quote({rand_val(r)})"
    if k == 12:
        return f"(SELECT group_concat(quote(key)||'|'||quote(value)||'|'||type||'|'||quote(atom)||'|'||id||'|'||quote(parent)||'|'||fullkey||'|'||path, ' ; ') FROM json_each({doc}, {p}))"
    if k == 13:
        return f"(SELECT group_concat(quote(key)||'|'||quote(value)||'|'||type||'|'||quote(atom)||'|'||id||'|'||quote(parent)||'|'||fullkey||'|'||path, ' ; ') FROM json_tree({doc}, {p}))"
    return f"(SELECT json_group_array(value) FROM json_each({doc})), (SELECT json_group_object(fullkey, value) FROM json_tree({doc}))"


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
    out = subprocess.run([a.bin, "--json"], input=sql.encode(), capture_output=True).stdout.decode()
    differ = 0
    for e, line in zip(exprs, out.splitlines()):
        try:
            want = list(con.execute("SELECT " + e).fetchone())
        except Exception as ex:
            want = "ERROR"
        got = json.loads(line)
        g = got["rows"][0] if got.get("ok") else "ERROR"
        same = g == want
        if not same and isinstance(g, list) and isinstance(want, list) and len(g) == len(want):
            same = all(x == y or (isinstance(y, float) and isinstance(x, (int, float)) and abs(x - y) <= 1e-12 * max(1, abs(y)))
                       for x, y in zip(g, want))
        if not same:
            differ += 1
            print(f"DIFF {e[:300]}: sqlite {str(want)[:300]}, minidb {str(g)[:300]}")
    print(f"{len(exprs)} expressions, {differ} differ")


if __name__ == "__main__":
    main()
