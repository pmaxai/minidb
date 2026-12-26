#!/usr/bin/env python3
"""Lookups in indexes of several columns (ixpick.c): random tables with
random indexes, queries with equalities, IN lists, bounds and IS NULL on
some of their columns, bounds on the rowid, ORDER BY and LIMIT, correlated
subqueries and joins, UPDATEs and DELETEs by such conditions, changes in
between; every answer compared with sqlite3's. Rows without a full order are compared sorted, with
a LIMIT by their ORDER BY columns.

usage: tools/probe_index_pick.py [--bin B] [--seed S] [--rounds N] [--rows N] [--show N] [--file] [--script FILE]"""
import argparse, json, os, random, sqlite3, subprocess, tempfile

COLS = "abcd"


def value(r, c, few):
    if c == "a":
        return r.choice(["NULL"] + [str(r.randint(0, few))] * 12)
    if c == "b":
        return r.choice(["NULL"] + ["'%s'" % r.choice(["x", "y", "zz", "abcdefgh%d" % r.randint(0, few), "abcdefgh", "k%d" % r.randint(0, few)])] * 9)
    if c == "c":
        return r.choice(["NULL"] + ["%.1f" % (r.randint(0, 40 * few) / 10)] * 5 + [str(r.randint(0, 4 * few))] * 5 + ["'t'"])
    return str(r.randint(0, 100000))


def bound(r, c, few, outer=None):
    if outer and r.random() < 0.7:
        return "%s.%s" % (outer, r.choice([c, c, r.choice(COLS)]))
    v = value(r, c, few)
    return v if r.random() < 0.95 or v == "NULL" else (v if v[0] == "'" else "'%s'" % v)


def term(r, c, few, p="", outer=None):
    c1 = p + c
    k = r.random()
    if k < 0.45:
        return "%s = %s" % ((c1, bound(r, c, few, outer)) if r.random() < 0.9 else (bound(r, c, few, outer), c1))
    if k < 0.58:
        return "%s IN (%s)" % (c1, ", ".join(value(r, c, few) for _ in range(r.randint(1, 4))))
    if k < 0.62:
        return "%s IN (SELECT %s FROM s WHERE k < %d)" % (c1, c, r.randint(0, 6))
    if k < 0.68:
        return "%s IS %s" % (c1, r.choice(["NULL", "NULL", "NOT NULL", bound(r, c, few, outer)]))
    if k < 0.78:
        return "%s BETWEEN %s AND %s" % (c1, bound(r, c, few, outer), bound(r, c, few, outer))
    if k < 0.97:
        return "%s %s %s" % (c1, r.choice(["<", "<=", ">", ">="]), bound(r, c, few, outer))
    return "%s <> %s" % (c1, bound(r, c, few))


def id_term(r, p, outer):
    """A bound on the rowid, which every index holds last."""
    def end():
        if outer and r.random() < 0.7:
            return "%s.%s%s" % (outer, r.choice(["id", "id", "id", "a", "b", "c"]), r.choice(["", "", " + 5", " * 20"]))
        v = r.choice([r.randint(0, 40), r.randint(0, 400), r.randint(0, 9000)])
        return r.choice(["%d"] * 8 + ["%d.5", "'%d'", "'x%d'", "NULL"]).replace("%d", str(v))
    c = p + r.choice(["id", "id", "rowid"])
    if r.random() < 0.3:
        return "%s BETWEEN %s AND %s" % (c, end(), end())
    return "%s %s %s" % ((c, r.choice(["<", "<=", ">", ">="]), end()) if r.random() < 0.8 else (end(), r.choice("<>"), c))


def where(r, few, p="", outer=None):
    cs = [r.choice(COLS) for _ in range(r.choice([1, 2, 2, 2, 3, 3, 4]))]
    ts = [term(r, c, few, p, outer) for c in cs]
    if r.random() < 0.25:  # an OR, or a list of row values
        if r.random() < 0.6:
            sides = [" AND ".join(term(r, r.choice(COLS), few, p, outer) for _ in range(r.choice([1, 1, 2]))) for _ in range(r.choice([2, 2, 3]))]
            if r.random() < 0.3:
                sides.append("%sid = %d" % (p, r.randint(1, 400)))
            ts[r.randrange(len(ts))] = "(%s)" % " OR ".join(sides)
        else:
            a, b = r.sample(COLS, 2)
            ts[r.randrange(len(ts))] = "(%s, %s) IN (%s)" % (p + a, p + b, ", ".join("(%s, %s)" % (value(r, a, few), value(r, b, few)) for _ in range(r.randint(1, 4))))
    if r.random() < 0.35:
        ts += [id_term(r, p, outer) for _ in range(r.choice([1, 1, 2]))]
    elif r.random() < 0.1:
        ts.append("%sb GLOB '%s'" % (p, r.choice(["x*", "abcdefgh*", "k1*", "k?", "*", "zz", "k[12]*", "abcdefgh?*"])))
    return " AND ".join(ts)


def query(r, few, rows):
    """SQL, and how to compare: None (as a set), or the ORDER BY columns' places."""
    k = r.random()
    if k < 0.3:
        return "SELECT id, a, b, c, d FROM t WHERE " + where(r, few), None
    if k < 0.65:
        cs = r.sample(COLS, r.choice([1, 1, 2, 2, 3])) + (["id"] if r.random() < 0.4 else [])
        desc = r.random() < 0.5
        w = " WHERE " + where(r, few) if r.random() < 0.9 else ""
        lim = " LIMIT %d" % r.choice([1, 3, 10, 50]) + (" OFFSET %d" % r.randint(0, 5) if r.random() < 0.2 else "") if r.random() < 0.7 else ""
        return "SELECT id, %s FROM t%s ORDER BY %s%s" % (", ".join(cs), w, ", ".join(c + (" DESC" if desc else "") for c in cs), lim), [i + 1 for i in range(len(cs))]
    if k < 0.72:
        return "SELECT %s FROM t WHERE %s" % (r.choice(["count(*)", "count(*)", "count(*), sum(d), min(b), max(c)", "min(id)", "max(id), count(*)"]), where(r, few)), None
    if k < 0.8:
        f = r.choice(["count(*)", "max(d)", "sum(x.d)", "min(x.id)"])
        return "SELECT o.id, (SELECT %s FROM t x WHERE %s) FROM s o" % (f, where(r, few, "x.", "o")), None
    if k < 0.83:  # values in a whole column of t, for few and for many rows
        c, c2 = r.choice(COLS), r.choice(COLS + "i")
        c2 = "id" if c2 == "i" else c2 if r.random() < 0.3 else c
        some = r.choice(["", "", "", " WHERE a > 1"])
        if r.random() < 0.6:
            return "SELECT o.id, o.%s IN (SELECT %s FROM t%s), o.%s NOT IN (SELECT %s FROM t%s) FROM s o" % (c, c2, some, c, c2, some), None
        return "SELECT count(*) FROM t WHERE %s %sIN (SELECT %s FROM t%s)" % (c, r.choice(["", "NOT "]), c2, some), None
    if k < 0.86:
        if r.random() < 0.5:
            c = r.choice(COLS)
            rest = " AND " + where(r, few, "x.") if r.random() < 0.6 else ""
            return "SELECT o.id FROM %s o WHERE %sEXISTS (SELECT 1 FROM t x WHERE x.%s = o.%s%s)" % (r.choice(["s", "t"]), r.choice(["", "NOT "]), c, c, rest), None
        return "SELECT o.id FROM s o WHERE EXISTS (SELECT 1 FROM t x WHERE %s)" % where(r, few, "x.", "o"), None
    what, end = r.choice([("o.id, x.id", ""), ("o.id, count(*)", " GROUP BY o.id"), ("o.id, count(x.id), sum(x.d)", " GROUP BY o.id"), ("count(*)", "")])
    join = r.choice(["JOIN", "JOIN", "LEFT JOIN"])
    q = "SELECT %s FROM s o %s t x ON %s" % (what, join, where(r, few, "x.", "o"))
    if r.random() < 0.3 and rows <= 400:
        q += " JOIN t y ON y.a = x.a AND y.b = x.b AND " + where(r, few, "y.", r.choice("ox"))
    if r.random() < 0.4:
        q += " WHERE " + where(r, few, r.choice(["x.", "o."]), None)
    return q + end, None


def change(r, few, ids, fixed):
    """fixed: the columns of a unique index (which row wins depends on their order)"""
    k = r.random()
    if k < 0.3:
        rows = ["(%d, %s)" % (next(ids), ", ".join(value(r, c, few) for c in COLS)) for _ in range(r.choice([1, 1, 5, 60]))]
        return "INSERT OR IGNORE INTO t VALUES " + ", ".join(rows)
    if k < 0.6:
        c = r.choice([c for c in COLS if c not in fixed] or ["d"])
        return "UPDATE OR IGNORE t SET %s = %s WHERE %s" % (c, value(r, c, few), where(r, few))
    if k < 0.7:
        return "UPDATE OR IGNORE t SET d = d + 1 WHERE id = %d" % r.randint(1, 400)
    if k < 0.8:
        return "DELETE FROM t WHERE id = %d" % r.randint(1, 400)
    return "DELETE FROM t WHERE %s AND id %% 7 = 1" % where(r, few)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    ap.add_argument("--show", type=int, default=5)
    ap.add_argument("--file", action="store_true", help="in a file, with a new process every few statements")
    ap.add_argument("--script", help="write the statements up to the first difference here")
    a = ap.parse_args()
    n = bad = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        rows = a.rows or r.choice([40, 400, 5000, 9000])
        few = r.choice([3, 10, 60])
        ids = iter(range(rows + 1, 10 ** 9))
        setup = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b TEXT, c REAL, d)", "CREATE TABLE s (id INTEGER PRIMARY KEY, a INT, b TEXT, c REAL, d, k INT)"]
        for i in range(0, rows, 500):
            setup.append("INSERT INTO t VALUES " + ", ".join("(%d, %s)" % (j + 1, ", ".join(value(r, c, few) for c in COLS)) for j in range(i, min(i + 500, rows))))
        setup.append("INSERT INTO s VALUES " + ", ".join("(%d, %s, %d)" % (j, ", ".join(value(r, c, few) for c in COLS), j) for j in range(12)))
        for i in range(r.randint(1, 5)):
            cs = r.sample(COLS + "i", r.choice([1, 2, 2, 3, 3, 4]))
            unique = "UNIQUE " if "d" in cs and r.random() < 0.3 else ""
            setup.append("CREATE %sINDEX i%d ON t(%s)" % (unique, i, ", ".join("id" if c == "i" else c + r.choice(["", "", "", " DESC"]) for c in cs)))
        fixed = {c for s in setup if " UNIQUE INDEX " in s for c in s[s.rindex("("):]}
        script = []
        for _ in range(12):
            for _ in range(4):
                q = query(r, few, rows)
                script += [q] * (r.choice([1, 2, 3]))
            if r.random() < 0.7:
                script.append((change(r, few, ids, fixed), False))
        db = sqlite3.connect(":memory:")
        kept = []
        for s in setup:
            try:
                db.execute(s)
                kept.append(s)
            except sqlite3.Error:
                pass
        if a.file:  # (every few statements by a new process, which finds the table and its indexes in the file)
            path = tempfile.mktemp(suffix=".db")
            parts, i = [kept], 0
            while i < len(script):
                k = r.choice([1, 2, 5, 20])
                parts.append([q for q, _ in script[i : i + k]])
                i += k
            out = []
            for part in parts:
                out += subprocess.run([a.bin, "--json", path], input=";\n".join(part) + ";\n", capture_output=True, text=True).stdout.splitlines()
            for end in ("", "-lock", "-journal"):
                if os.path.exists(path + end):
                    os.unlink(path + end)
        else:
            out = subprocess.run([a.bin, "--json"], input=";\n".join(kept + [q for q, _ in script]) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(kept) + len(script):
            print("seed %d: %d answers for %d statements" % (seed, len(out), len(kept) + len(script)))
            bad += 1
            continue
        for (q, by), line in zip(script, out[len(kept):]):
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            n += 1
            if by is False:
                ok = got.get("ok") and got.get("changes") == db.execute("SELECT changes()").fetchone()[0]
            elif isinstance(want, str) or not got.get("ok"):
                ok = isinstance(want, str) and not got.get("ok")
            elif by is None:
                ok = sorted(map(repr, got["rows"])) == sorted(map(repr, want))
            else:
                ok = [[x[i] for i in by] for x in got["rows"]] == [[x[i] for i in by] for x in want]
            if not ok:
                bad += 1
                if a.script and bad == 1:
                    i = [x for x, _ in script].index(q)
                    open(a.script, "w").write(";\n".join(kept + [x for x, _ in script[: i + 1]]) + ";\n")
                if bad <= a.show:
                    print("seed %d (%d rows; %s):\n   %s" % (seed, rows, "; ".join(s for s in kept if " INDEX " in s), q))
                    print("   got  %s\n   want %s" % (str(got.get("rows", got))[:300], str(want)[:300]))
    print("%d statements, %d differ" % (n, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
