#!/usr/bin/env python3
"""The JSON functions, json_each and json_tree on random documents (JSON5,
broken, with escapes, as text and as JSONB), paths and edits, compared with
what two versions of SQLite agree on (tools/two_sqlites.py).
usage: python3 tools/probe_json.py [--bin BIN] [--seed N] [--n N]"""
import argparse, json, os, random, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import two_sqlites

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--n", type=int, default=6000)
ap.add_argument("--show", type=int, default=12)
opt = ap.parse_args()
r = random.Random(opt.seed)
KEYS = ["a", "b", "x.y", "key with space", "A1", "1a", "", "n", "arr", "é", "x_y", "a[0]", "日本", "0", "-1", "$"]
DOCS5 = ["{a:1, b:0x1F, c:.5, d:+3, e:Infinity, f:NaN}", "['x\\'y', \"\\x41\", 5.]", "[1,2,]", "{\"a\":1,}",
         "/* c */ [1, // x\n 2]", "[1 2]", "{\"a\" 1}", "", "[", "nul", "\"a\tb\"", "[\"\\u00e9\\n\"]",
         "{\"a\":1,\"a\":2}", " 12 ", "1.50e+03", "-0", "[1e999]", "[-1e400]", "[123456789012345678901]", "{\"a\":{\"b\":[1,{\"c\":null}]}}",
         "null", "true", "\"x\"", "[[[[]]]]", "{\"\":{\"\":1}}", "[0,-0.0,1E5,1e-5,0.10]", "'single'", "[NaN,-Infinity]", "{\"a\":[1,2,3],\"b\":{\"a\":4}}", "[1,2,3,4,5,6,7,8,9,10,11,12]"]


def value(d=0):
    k = r.random()
    if d > 2 or k < 0.4:
        return r.choice([None, True, False, 0, 1, -7, 3.25, 1e20, 0.1, "s", "Straße", "x\"y", "a\\b", "tab\there", "[1]", 12345678901234, "", "😀", "null", "a/b", "\x01"])
    if k < 0.7:
        return [value(d + 1) for _ in range(r.randint(0, 4))]
    return {r.choice(KEYS): value(d + 1) for _ in range(r.randint(0, 4))}


def text(s):
    return "'" + s.replace("'", "''") + "'"


def path():
    p = "$"
    for _ in range(r.randint(0, 3)):
        k = r.random()
        if k < 0.55:
            key = r.choice(KEYS)
            p += "." + (key if key.isalnum() and key and r.random() < 0.8 else '"' + key + '"')
        elif k < 0.85: p += "[%d]" % r.randint(0, 3)
        else: p += r.choice(["[#]", "[#-1]", "[#-2]", "[#-10]"])
    if r.random() < 0.03: p = r.choice(["a", "$.", "$[a]", "$x", "$[1", "", "$.a.", "$[-1]", "$[#-]", "$..a", "$.*"])
    return text(p)


def doc():
    k = r.random()
    if k < 0.55: t = text(json.dumps(value(), ensure_ascii=r.random() < 0.5, separators=r.choice([(",", ":"), (", ", ": "), (" , ", " : ")])))
    elif k < 0.85: t = text(r.choice(DOCS5))
    elif k < 0.9: return r.choice(["NULL", "12", "1.5", "-3"])
    else: return r.choice(["d", "e"])
    return "jsonb(%s)" % t if r.random() < 0.15 else t


def scalar():
    return r.choice(["1", "'txt'", "NULL", "2.5", "json('[1,2]')", "json_object('k', 1)", "'[1]'", "json_array()", "jsonb('{\"z\":0}')", "9223372036854775807", "1e100", "'ä\"'", "i", "s", "json(d)"])


def many(f, lo, hi):
    return ", ".join(f() for _ in range(r.randint(lo, hi)))


def expr():
    k = r.randint(0, 17)
    b = "b" if r.random() < 0.15 else ""
    if b and k not in (14, 15): b = r.choice(["", "b"])
    wrap = "json(%s)" if b else "%s"
    if k == 0: return "json(%s)" % doc()
    if k == 1: return "json_valid(%s), json_valid(%s, %d)" % (doc(), doc(), r.randint(1, 8))
    if k == 2: return "json_type(%s, %s), json_type(%s)" % (doc(), path(), doc())
    if k in (3, 4): return "json_extract(%s, %s)" % (doc(), many(path, 1, 3))
    if k == 5: return "%s -> %s, %s ->> %s" % (doc(), path(), doc(), path())
    if k == 6: return "%s -> %s, %s ->> %s" % (doc(), r.choice(["'a'", "'b'", "0", "1", "'x.y'", "2", "'A1'", "'key with space'"]), doc(), r.choice(["'a'", "'b'", "0", "1", "'x.y'", "2", "'n'"]))
    if k == 7: return (wrap + ", " + wrap) % ("json%s_array(%s)" % (b, many(scalar, 0, 4)), "json%s_object('a', %s, 'b', %s)" % (b, scalar(), scalar()))
    if k == 8: return "json_array_length(%s, %s), json_array_length(%s)" % (doc(), path(), doc())
    if k in (9, 10): return wrap % ("json%s_%s(%s, %s)" % (b, r.choice(["set", "insert", "replace"]), doc(), ", ".join("%s, %s" % (path(), scalar()) for _ in range(r.randint(1, 3)))))
    if k == 11: return wrap % ("json%s_remove(%s, %s)" % (b, doc(), many(path, 1, 3)))
    if k == 12: return "json_quote(%s)" % scalar()
    if k == 13: return "json_error_position(%s)" % doc()
    if k == 14: return "json_patch(%s, %s)" % (doc(), doc())
    if k == 15: return "json_group_array(%s), json_group_object(coalesce(s, 'k'), %s)" % (scalar(), scalar())
    if k == 16: return "typeof(json_extract(%s, %s)), hex(jsonb(%s))" % (doc(), path(), doc())
    return "json(%s) = json(%s), length(json(%s))" % (doc(), doc(), doc())


def statement():
    if r.random() < 0.3:
        f, cols = r.choice(["json_each", "json_tree"]), "key, value, type, atom, id, parent, fullkey, path"
        args = doc() + (", " + path() if r.random() < 0.5 else "")
        if r.random() < 0.6: return "SELECT %s FROM %s(%s)" % (cols, f, args.replace("(d)", "('1')") if args[0] not in "de" else "'[1]'")
        return "SELECT t.i, x.key, x.value, x.type, x.fullkey FROM t, %s(%s) AS x%s ORDER BY t.i, x.id, x.fullkey" % (f, args, r.choice(["", " WHERE x.type = 'integer'", " WHERE x.key = 'a'", " WHERE x.atom IS NOT NULL"]))
    return "SELECT %s FROM t%s" % (expr(), r.choice(["", " WHERE i = 1", " WHERE i < 3"]))


setup = ["CREATE TABLE t(i INTEGER PRIMARY KEY, d TEXT, e BLOB, s TEXT)"]
setup += ["INSERT INTO t VALUES (%d, %s, jsonb(%s), %s)" % (i, text(json.dumps(value(), ensure_ascii=False)), text(json.dumps(value())), r.choice(["'a'", "NULL", "'b c'", "'ä'"])) for i in range(1, 7)]
sys.exit(two_sqlites.compare(opt.bin, setup + [statement() for _ in range(opt.n)], None, opt.show) > 0)
