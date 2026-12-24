#!/usr/bin/env python3
"""json_extract, ->, ->>, json_valid and json_each on texts that are nearly
JSON (jsonskim.c reads them without a tree): random documents with blanks,
escapes, repeated keys, deep nesting and JSON5 forms, one in two with a few
characters changed, against sqlite3.

usage: tools/probe_json_skim.py [--bin ./minidb] [--n 20000] [--seed 1]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys

KEYS = ["a", "b", "x.y", "key with space", "A1", "", "n", "é", "a\\u0062", "q\\\"q", "[0]", "$"]
SCALARS = ["null", "true", "false", "0", "-1", "12", "3.25", "1e3", "1E-2", "-0", "-0.0", "123456789012345678901", '"s"', '""', '"a\\nb"', '"\\u00e9x"', '"\\ud83d\\ude00"',
           '"a longer text, longer than eight bytes"', '"[1]"', '"{}"', "0.5", "1.0"]
FIVE = ["+1", ".5", "5.", "0x1F", "'x'", "NaN", "Infinity", "01", "1.e3", '"\\x41"', '"tab\there"', "nul", "True", '"\\q"', "// c\n1", "/* c */ 2", '"open', "{a:1}", "[1,]", '{"a":1,}', "-", '"\\u12"']


def blank(r):
    return r.choice(["", "", "", "", " ", "\n", "\t ", " \r\n"])


def doc(r, d=0):
    k = r.random()
    if d > 3 or k < 0.35:
        return r.choice(SCALARS) if r.random() < 0.97 else r.choice(FIVE)
    if k < 0.6:
        return "[" + blank(r) + ",".join(blank(r) + doc(r, d + 1) + blank(r) for _ in range(r.randint(0, 4))) + "]"
    return "{" + blank(r) + ",".join(blank(r) + '"' + r.choice(KEYS) + '"' + blank(r) + ":" + blank(r) + doc(r, d + 1) + blank(r) for _ in range(r.randint(0, 4))) + "}"


def broken(r, s):
    for _ in range(r.randint(1, 2)):
        i = r.randint(0, len(s))
        k = r.random()
        if k < 0.4:
            s = s[:i] + s[i + 1:]
        elif k < 0.8:
            s = s[:i] + r.choice(list('{}[]",:\\ -0.eut')) + s[i:]
        else:
            s = s[:i]
    return s


def path(r):
    p = "$"
    for _ in range(r.choice([0, 1, 1, 1, 2, 2, 3])):
        k = r.random()
        if k < 0.6:
            key = r.choice(["a", "b", "x.y", "key with space", "A1", "", "n", "é", "ab", "q\"q", "[0]", "$"])
            p += "." + key if key in ("a", "b", "A1", "n", "ab", "é") and r.random() < 0.8 else '."' + key + '"'
        else:
            p += r.choice(["[0]", "[1]", "[2]", "[00]", "[#-1]", "[#]", "[10]"])
    return p if r.random() < 0.97 else r.choice(["$.", "$[", "$x", "a", "$[a]", "$..a", "$.a[", ""])


def q(s):
    return "'" + s.replace("'", "''") + "'"


def same(a, b):  # (minidb prints -0.0 as 0.0)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(map(same, a, b))
    return a == b and isinstance(a, float) == isinstance(b, float)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=20000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    r = random.Random(a.seed)
    st = []
    while len(st) < a.n:
        d = doc(r)
        if r.random() < 0.01:
            d = "[" * r.choice([900, 1000, 1001, 1010]) + "1" + "]" * r.choice([900, 1000, 1001, 1010])
        if r.random() < 0.5:
            d = broken(r, d)
        d, p = q(blank(r) + d + blank(r)), q(path(r))
        label = q(r.choice(["a", "b", "x.y", "[0]", "[1].a", "[#-1]", "[]", "[1][0]", "[x]", "ab", "é", "n"]))
        st.append(r.choice([f"SELECT json_extract({d}, {p}), typeof(json_extract({d}, {p}))", f"SELECT {d} -> {p}, {d} ->> {p}", f"SELECT {d} -> {label}, {d} ->> {label}",
                            f"SELECT {d} ->> {r.randint(-2, 3)}", f"SELECT json_valid({d}), json_valid({d}, 2)",
                            f"SELECT key, value, type, atom FROM json_each({d}, {p})", f"SELECT o.x, e.key, e.value, e.type FROM (SELECT 1 AS x) o, json_each({d}, {p}) e",
                            f"SELECT e.value, e.fullkey, e.path FROM (SELECT 1 AS x) o, json_each({d}, {p}) e"]))
    out = subprocess.run([a.bin, "--json"], input="\n".join(s + ";" for s in st) + "\n", capture_output=True, encoding="utf-8", errors="replace").stdout.split("\n")[:-1]
    db = sqlite3.connect(":memory:")
    db.text_factory = lambda b: b.decode("utf-8", "replace")
    differ = fail = 0
    if len(out) != len(st):
        print("%d answers for %d statements" % (len(out), len(st)))
        differ += 1
    for s, line in zip(st, out):
        got = json.loads(line)
        try:
            want = [list(x) for x in db.execute(s)]
        except sqlite3.Error as e:
            want = str(e)
            fail += 1
        if not (not got["ok"] if isinstance(want, str) else got["ok"] and same(got["rows"], want)):
            differ += 1
            if differ <= 8 and len(s) < 700:
                at = line.find('"rows"') if got["ok"] else 0
                print("%s\n  minidb %s\n  sqlite %s" % (s.replace("\n", " "), line[at:at + 300], str(want)[:300]))
    print("%d statements, %d fail, %d differ" % (len(st), fail, differ))
    return differ != 0


if __name__ == "__main__":
    sys.exit(main())
