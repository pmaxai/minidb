#!/usr/bin/env python3
"""Joins of 2 to 4 tables (chains c - o - i - p, FROM in any order, commas,
LEFT JOINs) with conditions on any of them, against sqlite3: the answers
(as sets), and how often the plan, the order of the loops and the order of
the rows without ORDER BY are SQLite's, with the plans that differ most
often. --mixed: columns of other types (also without one, or NOCASE), NULLs
and values that do not fit them: terms carried over an equality (b.y = 5
and a.x = b.y give a.x = 5) must not lose rows. --big: 5000 rows (column
copies). Exit 1 on a wrong answer.

usage: tools/probe_join_plans.py [--bin B] [--seed S] [--queries N] [--rounds N] [--left SHARE] [--mixed] [--big] [--plans]"""
import argparse
import collections
import json
import os
import random
import re
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ONS = {("o", "c"): "o.cust = c.id", ("o", "i"): "i.oid = o.id", ("i", "p"): "i.prod = p.id"}
WHERE = {
    "o": ["o.id = {a}", "o.id < {a}", "o.id BETWEEN {a} AND {b}", "o.id > {a}", "o.cust = {k}", "o.cust < {k}", "o.cust BETWEEN {k} AND {l}",
          "o.day = '2026-03-04'", "o.day >= '2026-10-01'", "o.day BETWEEN '2026-03-01' AND '2026-03-31'", "o.amount > 50", "o.status = 'open'",
          "o.id IN (3, 5, {a})", "o.cust IN ({k}, {l})", "o.cust > {k} AND o.cust < {l}", "o.status IS NULL", "{k} < o.cust", "o.cust + 0 = {k}"],
    "c": ["c.id = {k}", "c.id < {k}", "c.id BETWEEN {k} AND {l}", "c.city = 'city3'", "c.city > 'city7'", "c.vip = 1", "c.name = 'n7'",
          "c.id IN ({k}, {l})", "c.city BETWEEN 'city2' AND 'city4'", "c.id = '{k}'", "c.id > {k}.5"],
    "i": ["i.oid = {a}", "i.oid BETWEEN {a} AND {b}", "i.prod = {k}", "i.prod < {k}", "i.n = 3", "i.n > 4 AND i.n < 7", "i.oid > {a}", "i.prod IS NOT NULL",
          "i.prod >= '{k}'"],
    "p": ["p.id = {k}", "p.id < {k}", "p.label = 'l3'", "p.price > 20", "p.id BETWEEN {k} AND {l}", "p.label <> 'l3'"]}
SHOWN = {"o": ["id", "cust", "day"], "c": ["id", "name"], "i": ["oid", "n"], "p": ["id", "label"]}


def setup(r, mixed, big):
    def typ(t):
        return r.choice(["INT", "INTEGER", "TEXT", "REAL", "", "NUMERIC", "TEXT COLLATE NOCASE", "BLOB"]) if mixed else t

    def key(t):
        return r.choice(["INTEGER PRIMARY KEY"] * 3 + [typ(t), typ(t) + " UNIQUE"]) if mixed else "INTEGER PRIMARY KEY"

    def val(v):
        if not mixed or r.random() < 0.6:
            return str(v)
        return r.choice(["'%d'" % v, "%d.0" % v, "%d.5" % v, "NULL", "'a%d'" % (v % 9), "'A%d'" % (v % 9), "x'31'", "' %d'" % v])

    def uniq(v, decl):
        return str(v) if "PRIMARY" in decl else val(v)

    ck, ok, pk = key("INT"), key("INT"), key("INT")
    n = 5000 if big else 600
    out = [f"CREATE TABLE o (id {ok}, cust {typ('INT')}, day TEXT, amount REAL, status TEXT)",
           f"CREATE TABLE c (id {ck}, name TEXT, city TEXT, vip INT)",
           f"CREATE TABLE i (oid {typ('INT')}, prod {typ('INT')}, n INT)",
           f"CREATE TABLE p (id {pk}, label TEXT, price REAL)",
           "CREATE INDEX o_cust ON o (cust)", "CREATE INDEX o_day ON o (day)", "CREATE INDEX c_city ON c (city)", "CREATE INDEX i_oid ON i (oid)",
           "CREATE INDEX i_prod ON i (prod)"]
    out.append("INSERT OR IGNORE INTO o VALUES " + ", ".join("(%s, %s, '2026-%02d-%02d', %d, %s)" % (
        uniq(k, ok), val(r.randint(0, 60)), r.randint(1, 12), r.randint(1, 28), r.randint(0, 100),
        r.choice(["'open'", "'paid'", "'sent'"] + ["NULL"] * mixed)) for k in range(1, n + 1)))
    out.append("INSERT OR IGNORE INTO c VALUES " + ", ".join("(%s, 'n%d', 'city%d', %d)" % (uniq(k, ck), k, k % 9, k % 5 == 0) for k in range(61)))
    out.append("INSERT OR IGNORE INTO i VALUES " + ", ".join("(%s, %s, %d)" % (val(r.randint(1, n + 40)), val(r.randint(0, 45)), r.randint(1, 9)) for _ in range(2 * n)))
    out.append("INSERT OR IGNORE INTO p VALUES " + ", ".join("(%s, 'l%d', %d)" % (uniq(k, pk), k % 7, r.randint(0, 50)) for k in range(41)))
    return out


def query(r, left, same=0.0):
    path = ["c", "o", "i", "p"]
    n = r.choice([2, 2, 2, 3, 3, 4])
    first = r.randint(0, 4 - n)
    ts = path[first:first + n]
    ons = [ONS.get((a, b)) or ONS[(b, a)] for a, b in zip(ts, ts[1:])]
    lo = hi = r.randrange(n)
    order = [lo]
    while len(order) < n: # each table next to one that is there
        x = r.choice([x for x in (lo - 1, hi + 1) if 0 <= x < n])
        order.append(x)
        lo, hi = min(lo, x), max(hi, x)
    sql, seen, extra, comma = ts[order[0]], {order[0]}, [], r.random() < 0.2
    for x in order[1:]:
        on = ons[min(x, x + 1 if x + 1 in seen else x - 1)]
        if r.random() < 0.3:
            on = " = ".join(reversed(on.split(" = ")))
        if r.random() < same:
            on = on.replace(" = ", " IS ")
        if comma:
            sql += ", " + ts[x]
            extra.append(on)
        else:
            sql += (" LEFT JOIN " if r.random() < left else " JOIN ") + ts[x] + " ON " + on
        seen.add(x)
    a, k = r.randint(1, 600), r.randint(0, 40)
    terms = extra + [r.choice(WHERE[t]).format(a=a, b=a + r.choice([5, 60]), k=k, l=k + r.choice([1, 9])) for t in ts if r.random() < 0.45]
    cols = r.choice(["*", "count(*)", ", ".join(t + "." + r.choice(SHOWN[t]) for t in ts)])
    return "SELECT %s FROM %s%s" % (cols, sql, " WHERE " + " AND ".join(terms) if terms else "")


def shape(lines):
    out = []
    for line in lines:
        m = re.match(r"(?:LEFT-JOIN )?(SCAN|SEARCH) (\w+)(.*)", line)
        if not m:
            continue
        d = m[3]
        ix = re.search(r"INDEX (\w+)", d)
        if m[1] == "SCAN":
            how = "scan covering" if "COVERING" in d else "scan"
        else:
            how = "auto" if "AUTOMATIC" in d else "rowid" if "INTEGER PRIMARY KEY" in d else ix[1] if ix else "?"
            how += "" if "=?" in d else " range"
        out.append(m[2] + ":" + how)
    return out


def plain(rows):
    return sorted(json.dumps([{"blob": v.hex()} if isinstance(v, bytes) else v for v in row]) for row in rows)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--queries", type=int, default=500)
    ap.add_argument("--left", type=float, default=0.3)
    ap.add_argument("--is", dest="same", type=float, default=0.1, help="share of ON conditions with IS")
    ap.add_argument("--mixed", action="store_true")
    ap.add_argument("--big", action="store_true")
    ap.add_argument("--plans", action="store_true", help="list the plans that differ")
    a = ap.parse_args()
    total = plan = loops = rows = wrong = 0
    kinds, example = collections.Counter(), {}
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        start = setup(r, a.mixed, a.big)
        qs = [query(r, a.left, a.same) for _ in range(a.queries)]
        script = start + [x for q in qs for x in ("EXPLAIN QUERY PLAN " + q, q)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(script) + ";\n", capture_output=True, text=True).stdout.splitlines()[len(start):]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for sql in start:
            db.execute(sql)
        for i, q in enumerate(qs):
            total += 1
            want = [list(x) for x in db.execute(q)]
            got = json.loads(out[2 * i + 1])
            if plain(want) != sorted(json.dumps(x) for x in got.get("rows", [["?"]])):
                wrong += 1
                if wrong < 6:
                    print("WRONG seed %d: %s\n  %s\n  sqlite %d rows %s\n  minidb %s" % (seed, "; ".join(start[:4]), q, len(want), str(want)[:200], out[2 * i + 1][:200]))
                continue
            theirs = shape(x[3] for x in db.execute("EXPLAIN QUERY PLAN " + q))
            ours = shape(x[3] for x in json.loads(out[2 * i])["rows"])
            plan += theirs == ours
            loops += [x.split(":")[0] for x in theirs] == [x.split(":")[0] for x in ours]
            rows += plain(want) == plain(got["rows"]) and [plain([x]) for x in want] == [[json.dumps(x)] for x in got["rows"]]
            if theirs != ours:
                kinds[" ".join(theirs) + "  |  " + " ".join(ours)] += 1
                example.setdefault(" ".join(theirs) + "  |  " + " ".join(ours), q)
    print("%d joins, %d wrong; as SQLite: plan %d, order of the loops %d, order of the rows %d" % (total, wrong, plan, loops, rows))
    if a.plans:
        for k, n in kinds.most_common(25):
            print("%4d  %s\n      %s" % (n, k, example[k]))
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
