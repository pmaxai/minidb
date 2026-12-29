#!/usr/bin/env python3
"""Views on views: random stacks of queries (joins, LEFT JOINs, groups, first
rows of partitions, UNION ALL, DISTINCT, LIMIT, renamed columns), each a view,
a WITH table or a subquery that reads the one below, and conditions on the top
one's columns, which go down as far as they may (push.c, itemcols.c), or
several reads of it, each with its own (cteown.c), against sqlite3. Columns of different affinities and collations, keys that are NULL or
texts, conditions on a join's other side, tables of 60 to 9000 rows.

    python3 tools/probe_stacked.py [--bin ./minidb] [--seed 1] [--rounds 40]
"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options
from wrap_shell import equal

OPT = options(40)
QUERIES = 40


def tables(r):
    n, m = r.choice([60, 300, 5000, 9000]), r.choice([12, 80, 600])
    ktype = r.choice(["INT", "INT", "INTEGER", "TEXT", "", "NUMERIC", "REAL"])
    coll = r.choice(["", "", " COLLATE NOCASE"])
    out = ["CREATE TABLE o (id INTEGER PRIMARY KEY, k %s, a INT, b TEXT%s, x REAL, m)" % (ktype, coll),
           "CREATE TABLE u (id INTEGER PRIMARY KEY, code %s, name TEXT%s, g INT)" % (r.choice(["INT", "TEXT", "INTEGER UNIQUE"]), r.choice(["", "", " COLLATE NOCASE", " UNIQUE"]))]
    key = lambda: "NULL" if r.random() < 0.05 else str(r.randrange(1, m + 4)) if r.random() < 0.95 else r.choice(["'3'", "2.5", "'x'", "4.0" if ktype else "4", "'05'"])  # (which of 4 and 4.0 stands for both is left open)
    rows = ["(%d, %s, %s, '%s', %.2f, %s)" % (i, key(), r.choice(["NULL"] + list("012345678")), r.choice("abcABC") + r.choice(["", "", " "]), r.random() * 50, r.choice(["1", "2", "'2'", "'t'", "2.5", "NULL"])) for i in range(1, n + 1)]
    out += ["INSERT INTO o VALUES " + ", ".join(rows[i:i + 1000]) for i in range(0, n, 1000)]
    out.append("INSERT INTO u VALUES " + ", ".join("(%d, %d, '%s%d', %d)" % (i, m + 1 - i, r.choice("nN"), i, r.randrange(6)) for i in range(1, m + 1)))
    for c in ("o (k)", "o (k, a)", "o (b)", "u (g)", "o (a)"):
        if r.random() < 0.35: out.append("CREATE INDEX i%d ON %s" % (len(out), c))
    return out


def level(r, src, cols):
    """A query that reads src (columns cols: name -> what it is), and its columns."""
    key = [c for c in cols if cols[c] == "key"]
    k = r.choice(key) if key else None
    num = [c for c in cols if cols[c] in ("num", "key")] or list(cols)
    kind = r.choice(["star", "star", "some", "join", "join", "ujoin", "ujoin", "group", "group", "first", "first", "union", "distinct", "limit"])
    if kind == "distinct" and r.nocase: kind = "star"  # (which of 'a' and 'A' stands for both is left open)
    if kind == "star" or not k:
        return "SELECT %s FROM %s p%s" % (r.choice(["*", "p.*"]), src, r.choice(["", " WHERE %s" % cond(r, "p.", cols)])), dict(cols)
    if kind == "some":
        out, sel = {}, []
        for c in r.sample(list(cols), r.randint(1, len(cols))) + [k]:
            if c in out: continue
            if r.random() < 0.25:
                sel.append("%s AS %s_" % (c, c))
                out[c + "_"] = cols[c]
            elif r.random() < 0.1:
                sel.append(r.choice(["%s + 1 AS %s1", "coalesce(%s, 3) AS %s1", "+%s AS %s1", "CAST(%s AS TEXT) AS %s1", "%s || '' AS %s1", "%s COLLATE NOCASE AS %s1"]) % (c, c))
                out[c + "1"] = "num"
            else:
                sel.append(c)
                out[c] = cols[c]
        return "SELECT %s FROM %s" % (", ".join(sel), src), out
    if kind == "join":
        out = {**{c: t for c, t in cols.items() if c not in ("uname", "ug")}, "uname": "text", "ug": "num"}
        names = ", ".join("p." + c for c in out if c in cols) if len(out) != len(cols) + 2 or r.random() < 0.4 else "p.*"
        return "SELECT %s, u.name AS uname, u.g AS ug FROM %s p %s u ON %s%s" % (names, src, r.choice(["JOIN", "JOIN", "LEFT JOIN"]), r.choice(["u.id = p.%s", "p.%s = u.id", "u.code = p.%s"]) % k, r.choice(["", "", " WHERE u.g < 4", " AND u.g > 1"])), out
    if kind == "ujoin":
        out = {"uid": "key", "uname": "text", "ug": "num"}
        rest = [c for c in cols if c not in out]
        r.shuffle(rest)
        rest = rest[:r.randint(1, 4)]
        out.update({c: cols[c] for c in rest})
        return "SELECT u.id AS uid, u.name AS uname, u.g AS ug%s FROM %s %s %s p ON %s" % ("".join(", p." + c for c in rest), r.choice(["u", "(SELECT * FROM u) u", "(SELECT id, name, g FROM u WHERE g <> 5) u"]), r.choice(["JOIN", "LEFT JOIN"]), src, r.choice(["u.id = p.%s", "p.%s = u.id", "p.%s = +u.id"]) % k), out
    if kind == "group":
        a, b = r.choice(num), r.choice(num)
        return "SELECT %s, count(*) AS n, max(%s) AS mx, sum(%s) AS sm FROM %s%s GROUP BY %s%s" % (k, a, b, src, r.choice(["", " WHERE %s" % cond(r, "", cols)]), r.choice([k, "1"]), r.choice(["", " HAVING count(*) > 1"])), {k: "key", "n": "num", "mx": "num", "sm": "num"}
    if kind == "first":
        if "rn" in cols: return "SELECT * FROM %s WHERE rn = 1" % src, dict(cols)
        by = ", ".join("quote(%s)%s" % (c, r.choice(["", " DESC"])) for c in cols)
        q = "SELECT *, row_number() OVER (PARTITION BY %s ORDER BY %s) AS rn FROM %s" % (r.choice([k, k, r.choice(list(cols))]), by, src)
        if r.random() < 0.5: q = "SELECT * FROM (%s) WHERE rn %s" % (q, r.choice(["= 1", "<= 2", "< 4"]))
        return q, {**cols, "rn": "num"}
    if kind == "union":
        return "SELECT * FROM %s %s SELECT * FROM %s WHERE %s" % (src, "UNION ALL" if r.nocase else r.choice(["UNION ALL", "UNION ALL", "UNION"]), src, cond(r, "", cols)), dict(cols)
    if kind == "distinct":
        some = list(dict.fromkeys([k] + r.sample(list(cols), 1)))
        return "SELECT DISTINCT %s FROM %s" % (", ".join(some), src), {c: cols[c] for c in some}
    return "SELECT * FROM %s ORDER BY %s LIMIT %d" % (src, ", ".join("quote(%s)" % c for c in cols), r.choice([5, 200, 100000])), dict(cols)


def cond(r, at, cols):
    c = r.choice([c for c in cols if cols[c] == "key"] * 3 + list(cols))
    v = lambda: str(r.randint(1, 14)) if cols[c] == "key" else r.choice(["0", "1", "2", "3", "7", "2.5", "'2'"]) if cols[c] == "num" else r.choice(["'a'", "'B'", "'n4'", "'N7'", "'b '", "'c'"])
    form = r.choice(["%s = {0}", "%s = {0}", "%s = {0}", "{0} = %s", "%s IN ({0}, {1}, {2})", "%s IN ({0}, {1})", "%s < {0}", "%s >= {0}", "%s BETWEEN {0} AND {1}", "%s <> {0}", "%s IS {0}", "%s IS NULL", "%s IS NOT NULL", "%s LIKE {0}", "%s LIKE {0}", "%s = {0} COLLATE BINARY", "%s < {0} COLLATE NOCASE", "typeof(%s) = 'integer'", "%s || '' = {0}", "%s = {0} OR %s = {1}", "coalesce(%s, 1) < {0}"])
    return (form.replace("%s", at + c).format(v(), v(), v()) if " OR " not in form else "(" + form.replace("%s", at + c).format(v(), v(), v()) + ")")


def stack(r, i):
    """Statements first, a WITH, what the query reads, and its columns."""
    src, cols = "o", {"id": "num", "k": "key", "a": "num", "b": "text", "x": "num", "m": "num"}
    first, ctes = [], []
    for j in range(r.randint(1, 4)):
        q, cols = level(r, src, cols)
        name = "v%d_%d" % (i, j)
        how = r.random()
        if how < 0.45 and not ctes:
            first.append("CREATE VIEW %s%s AS %s" % (name, " (%s)" % ", ".join(cols) if r.random() < 0.15 and "*" not in q else "", q))
            src = name
        elif how < 0.75:
            ctes.append("%s AS %s(%s)" % (name, r.choice(["", "", "MATERIALIZED "]), q))
            src = name
        else:
            src = "(%s)" % q
    return first, "WITH " + ", ".join(ctes) + " " if ctes else "", src, cols


def twice(r, w, src, cols):
    """The top one, a WITH table, read at several places, each with conditions of its own (cteown.c)."""
    key = r.choice([c for c in cols if cols[c] == "key"] or list(cols))
    where = lambda at, n=(0, 1, 1, 1, 2): "".join(" AND " + (r.choice(["%s%s = %d", "%s%s IN (%d, 3)", "%s%s IS %d"]) % (at, key, r.randint(1, 9)) if r.random() < 0.6 else cond(r, at, cols)) for _ in range(r.choice(n)))
    some = lambda at: "%s(quote(%s%s))" % (r.choice(["max", "min", "count", "count"]), at, r.choice(list(cols)))
    tail = lambda: r.choice(["", "", "", " ORDER BY %s LIMIT %d" % (", ".join("quote(%s)" % c for c in cols), r.choice([1, 4, 30]))])
    form = r.randrange(6)
    if form == 0: return w + " UNION ALL ".join("SELECT count(*), %s FROM %s y WHERE 1%s" % (some("y."), src, where("y.")) for _ in range(r.randint(2, 4)))
    if form == 1: return w + "SELECT " + ", ".join("(SELECT %s FROM %s y WHERE 1%s)" % (some("y."), src, where("y.")) for _ in range(r.randint(2, 4)))
    if form == 2: return w + r.choice([" UNION ALL ", " UNION ", " EXCEPT "][:1 if r.nocase else 3]).join("SELECT * FROM (SELECT * FROM %s WHERE 1%s%s)" % (src, where(""), tail()) for _ in range(2))
    if form == 3: return w + "SELECT count(*), %s, %s FROM %s y %s %s q ON q.%s = y.%s%s WHERE 1%s" % (some("y."), some("q."), src, r.choice(["JOIN", "JOIN", "LEFT JOIN"]), src, key, key, where("q.", (0, 0, 1)), where("y.") + where(r.choice(["y.", "q."]), (0, 1)))
    if form == 4: return w + "SELECT * FROM %s y WHERE y.%s %s (SELECT %s FROM %s q WHERE 1%s)%s" % (src, key, r.choice(["IN", "IN", "NOT IN"]), key, src, where("q."), where("y."))
    return w + "SELECT z.id, (SELECT count(*) FROM %s y WHERE y.%s = z.id%s), (SELECT count(*) FROM %s y WHERE 1%s) FROM u z WHERE z.id < 9" % (src, key, where("y.", (0, 1)), src, where("y."))


def query(r, i):
    first, w, src, cols = stack(r, i)
    if w and src[0] != "(" and r.random() < 0.5: return first, twice(r, w, src, cols)
    conds = [cond(r, "y.", cols) for _ in range(r.choice([0, 1, 1, 1, 2, 2]))]
    frm = "%s y" % src
    form = r.random()
    keys = [c for c in cols if cols[c] == "key"]
    if keys and r.random() < 0.3:
        frm = r.choice(["%s JOIN u z ON y.{0} = z.id", "u z JOIN %s ON z.id = y.{0}", "u z LEFT JOIN %s ON z.id = y.{0}"]).format(r.choice(keys)) % frm
        conds.append(r.choice(["z.id = 4", "z.id IN (2, 3, 9)", "z.id < 5", "z.name = 'n4'", "z.g = 2", "z.id BETWEEN 3 AND 6", "z.id = 5 AND z.g < 9"]))
    where = " WHERE " + " AND ".join(conds) if conds else ""
    if form < 0.25:
        q = "SELECT count(*), max(quote(y.%s)) FROM %s%s" % (r.choice(list(cols)), frm, where)
    elif form < 0.45:
        q = "SELECT y.* FROM %s%s ORDER BY %s LIMIT %d" % (frm, where, ", ".join("quote(y.%s)" % c for c in cols), r.choice([1, 5, 40]))
    elif form < 0.6 and keys:
        q = "SELECT z.id, (%sSELECT count(*) FROM %s y WHERE y.%s = z.id%s) FROM u z WHERE z.id < 9" % (w, src, r.choice(keys), "".join(" AND " + cond(r, "y.", cols) for _ in range(r.choice([0, 1]))))
        w = ""
    else:
        q = "SELECT y.* FROM %s%s" % (frm, where)
    return first, w + q


def main():
    total = bad = 0
    for seed in range(OPT.seed, OPT.seed + OPT.rounds):
        r = random.Random(seed)
        load = tables(r)
        r.nocase = "NOCASE" in load[0] + load[1]
        qs = [query(r, i) for i in range(QUERIES)]
        script = load + [s for f, q in qs for s in f + [q]]
        out = subprocess.run([OPT.bin, "--json"], input=";\n".join(script) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(script):
            print("seed %d: %d answers to %d statements" % (seed, len(out), len(script)))
            bad += 1
            continue
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load: db.execute(s)
        at = len(load)
        for first, q in qs:
            for s in first: db.execute(s)
            got = json.loads(out[at + len(first)])
            at += len(first) + 1
            total += 1
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            if isinstance(want, str) != (not got["ok"]) or (got["ok"] and not equal(got["rows"], want)):
                bad += 1
                if bad <= 5: print("seed %d: %s;\n   %s;\n   got  %s\n   want %s" % (seed, ";\n   ".join(s for s in load if s[0] == "C"), ";\n   ".join(first + [q]), str(got.get("rows", got))[:300], str(want)[:300]))
    print("%d queries, %d differ" % (total, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
