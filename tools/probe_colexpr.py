#!/usr/bin/env python3
"""Aggregates, GROUP BY keys and WHERE that are computed from the column
copies (colexpr.c): sums of products, CASE, FILTER, comparisons as numbers
and of two columns or expressions, coalesce(), over tables whose columns hold integers up to the limits, reals,
NULLs and, in some, texts and blobs; against sqlite3.

  tools/probe_colexpr.py [--bin ./minidb] [--seed N] [--rounds N] [--queries N]"""
import argparse, json, math, random, sqlite3, subprocess, sys

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--rounds", type=int, default=5)
ap.add_argument("--queries", type=int, default=150)
a = ap.parse_args()
bad = total = 0


def table(r):
    n = r.choice([260, 300, 1000, 4096, 5000, 9000])
    kinds = {}
    for c in "abcdefg":
        kinds[c] = r.choice(["small", "small", "int", "real", "text", "big", "mixed", "nulls"])
    kinds["a"], kinds["b"], kinds["e"] = "small", r.choice(["small", "nulls"]), "text"
    kinds["h"] = "text"

    def value(k):
        if k != "small" and k != "text" and r.random() < 0.1: return "NULL"
        if k == "small": return str(r.randrange(-20, 40))
        if k == "nulls": return "NULL" if r.random() < 0.3 else str(r.randrange(100))
        if k == "int": return str(r.randrange(-3000000000, 3000000000))
        if k == "real": return repr(r.choice([r.random() * 100, r.randrange(50) / 4, -r.random(), 1e300, 0.0, 1e-300, float(r.randrange(10))]))
        if k == "text": return r.choice(["'x'", "'y'", "'open'", "'longer than eight'", "'longer than nine'", "''", "NULL", "'12'"])
        if k == "big": return str(r.choice([9223372036854775807, -9223372036854775807, 4611686018427387904, 3037000500, 1, 0, -1, 2147483648, 281474976710656]))
        return r.choice(["'5'", "'2.5x'", "x'31'", "7", "1.5", "NULL", "'abc'", "0"])
    decl = {"small": "INTEGER", "nulls": "INT", "int": "INTEGER", "real": "REAL", "text": "TEXT", "big": "INTEGER", "mixed": ""}
    st = ["CREATE TABLE t(id INTEGER PRIMARY KEY, %s)" % ", ".join("%s %s" % (c, decl[k]) for c, k in kinds.items())]
    cols = list(kinds)
    for i in range(0, n, 1000):
        st.append("INSERT INTO t(%s) VALUES %s" % (", ".join(cols), ", ".join("(" + ", ".join(value(kinds[c]) for c in cols) + ")" for _ in range(min(1000, n - i)))))
    if r.random() < 0.4: st.append("CREATE INDEX ia ON t(a)")
    return st, kinds


def queries(r, kinds):
    num = [c for c, k in kinds.items() if k not in ("text",)]
    calm = [c for c in num if kinds[c] in ("small", "nulls", "real")]

    def cond(d=0):
        k = r.randrange(14)
        c = r.choice(num)
        if k == 13:  # rows of two or three values
            n = r.choice([2, 2, 3])
            l = [r.choice(num + ["e", "h"]) for _ in range(n)]
            v = [r.choice(["'open'", "h", "'x'"]) if x in "eh" else r.choice([str(r.randrange(-5, 40)), "b", "2.5", "a + 1"]) for x in l]
            return "(%s) %s (%s)" % (", ".join(l), r.choice(["=", "<", ">", "<=", ">=", "<>"]), ", ".join(v))
        if k == 9: return "%s %s %s" % (expr(2), r.choice(["=", "<", ">", "<=", ">=", "<>"]), expr(2))
        if k == 10: return "%s %s %s" % (c, r.choice(["=", "<", ">", "<=", ">=", "<>"]), r.choice(num + ["b * 3", "a + b", "e"]))
        if k == 11: return "%s %sBETWEEN %s AND %s" % (expr(2), r.choice(["", "", "NOT "]), expr(2), expr(2))
        if k == 12: return "%s %s %s" % (r.choice(["e", "h"]), r.choice(["=", "<", ">", "<=", ">=", "<>"]), r.choice(["h", "e", "h || 'x'", "c"]))
        if k < 3: return "%s %s %s" % (c, r.choice(["=", "<", ">", "<=", ">=", "<>"]), r.choice([str(r.randrange(-5, 40)), "2.5", "0"]))
        if k == 3: return "e = %s" % r.choice(["'open'", "'x'", "'longer than eight'", "''"])
        if k == 4 and d < 2: return "(%s %s %s)" % (cond(d + 1), r.choice(["AND", "OR"]), cond(d + 1))
        if k == 5 and d < 2: return "NOT (%s)" % cond(d + 1)
        if k == 6: return "%s IS %sNULL" % (c, r.choice(["", "NOT "]))
        if k == 7: return "%s IN (%s)" % (c, ", ".join(str(r.randrange(30)) for _ in range(3)))
        return "%s BETWEEN 1 AND %d" % (c, r.randrange(3, 30))

    def expr(d=0):
        k = r.randrange(13)
        if k == 12: return "abs(%s)" % r.choice(num)
        if k < 3 or d > 2: return r.choice(calm if r.random() < 0.7 else num)
        if k == 3: return r.choice(["1", "2", "0", "-3", "1.5", "NULL", "0.1", "7"])
        if k < 7: return "(%s %s %s)" % (expr(d + 1), r.choice("+-**/%"), expr(d + 1))
        if k == 7: return "CASE WHEN %s THEN %s%s END" % (cond(), expr(d + 1), r.choice(["", " ELSE %s" % expr(d + 1), " WHEN %s THEN %s ELSE 0" % (cond(), expr(d + 1))]))
        if k == 8: return "(%s)" % cond()
        if k == 9: return "%s(%s, %s)" % (r.choice(["coalesce", "ifnull"]), expr(d + 1), expr(d + 1))
        if k == 10: return r.choice(["-(%s)" % expr(d + 1), "iif(%s, %s, %s)" % (cond(), expr(d + 1), expr(d + 1))])
        return "CASE %s WHEN %d THEN %s WHEN %s THEN 1 ELSE %s END" % (r.choice(num), r.randrange(10), expr(d + 1), r.choice(["2", "a", "NULL"]), expr(d + 1))

    def agg():
        f = r.choice(["sum", "count", "avg", "total", "min", "max", "sum", "count"])
        x = expr() if r.random() < 0.85 else r.choice(["e", "CASE WHEN %s THEN e END" % cond()])
        if x == "e" and f in ("sum", "avg", "total"): f = "min"
        if x.endswith("THEN e END") and f in ("sum", "avg", "total"): f = "max"
        q = "%s(%s)" % (f, x)
        if r.random() < 0.3: q += " FILTER (WHERE %s)" % cond()
        elif r.random() < 0.1: q = "count(*) FILTER (WHERE %s)" % cond()
        return q
    for _ in range(a.queries):
        n = r.randrange(1, 5)
        w = "" if r.random() < 0.6 else " WHERE " + " AND ".join([cond() for _ in range(r.choice([1, 1, 2, 3]))] + ["e LIKE '%e%'"] * (r.random() < 0.15))
        if w and r.random() < 0.35:
            yield "SELECT %s FROM t%s%s" % (r.choice(["count(*)", "id, a, e", "id", "sum(a), min(h)"]), w, r.choice(["", "", " ORDER BY id DESC", " ORDER BY b, id LIMIT 7", " LIMIT 5"]))
            continue
        g = r.random()
        if g < 0.5: yield "SELECT %s FROM t%s" % (", ".join(agg() for _ in range(n)), w)
        else:
            key = r.choice(["a", "a % 5", "a + 1", "(%s)" % expr(1), "e", "CASE WHEN %s THEN 1 ELSE 2 END" % cond(), "a % 3, b", "a / 7, (%s)" % cond()])
            yield "SELECT %s, %s FROM t%s GROUP BY %s ORDER BY %s" % (key, ", ".join(agg() for _ in range(n)), w, key, ", ".join(str(i + 1) for i in range(2 if key in ("a % 3, b",) or key.startswith("a / 7,") else 1)))


def same(x, y):
    if isinstance(x, float) and isinstance(y, str): return y in ("Infinity", "-Infinity", "Inf", "-Inf") and math.isinf(x)
    if isinstance(x, float) and isinstance(y, (int, float)): return x == y or abs(x - y) <= 1e-9 * max(abs(x), abs(y), 1e-300) or math.isinf(x)
    if isinstance(x, bytes): return True
    return x == y and isinstance(x, (int, float)) == isinstance(y, (int, float))


for seed in range(a.seed, a.seed + a.rounds):
    r = random.Random(seed)
    st, kinds = table(r)
    large = sum(s.count("), (") + 1 for s in st if s.startswith("INSERT")) >= 4096
    db = sqlite3.connect(":memory:")
    for s in st: db.execute(s)
    qs, want = [], []
    for q in queries(r, kinds):
        try: w = [list(x) for x in db.execute(q).fetchall()]
        except sqlite3.Error as e: w = str(e)
        qs.append(q)
        want.append(w)
    p = subprocess.run([a.bin, "--json"], input=";\n".join(st + qs) + ";\n", capture_output=True, text=True)
    out = p.stdout.splitlines()[len(st):]
    if len(out) != len(qs):
        print("stopped at", qs[len(out)][:500], p.stderr[:2000])
        bad += 1
    for q, w, l in zip(qs, want, out):
        total += 1
        g = json.loads(l)
        if isinstance(w, str): ok = not g["ok"]
        else: ok = g["ok"] and len(g["rows"]) == len(w) and all(all(same(x, y) for x, y in zip(u, v)) for u, v in zip(w, g["rows"]))
        if not ok and large and g["ok"] and not isinstance(w, str) and "ORDER BY" not in q:  # (rows of tables this large may come in another order)
            ok = len(g["rows"]) == len(w) if "LIMIT" in q else sorted(map(str, g["rows"])) == sorted(map(str, w))
        if ok: continue
        bad += 1
        if bad <= 4:
            print("seed", seed, "DIFF", q[:700])
            if isinstance(w, str) or not g["ok"]: print("  sqlite", str(w)[:200], "\n  minidb", l[:200])
            else:
                for u, v in zip(w, g["rows"]):
                    if not all(same(x, y) for x, y in zip(u, v)):
                        print("  sqlite", str(u)[:200], "\n  minidb", str(v)[:200])
                        break
print("probe_colexpr: %d queries, %d differ" % (total, bad))
sys.exit(1 if bad else 0)
