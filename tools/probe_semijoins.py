#!/usr/bin/env python3
"""Rows with or without a partner in another table: [NOT] IN (SELECT …), [NOT]
EXISTS, count(*) = 0 and > 0, LEFT JOIN … IS NULL (colset.c, antijoin.c), with
keys of all kinds and NULLs, other conditions around and inside, in counts,
groups and lists, and with changes in between. Random tables, against sqlite3.

    python3 tools/probe_semijoins.py [--bin ./minidb] [--seed 1] [--rounds 12]
"""
import json
import random
import sqlite3
import subprocess
import sys

from probe_options import options

OPT = options(12)


def value(r, kind, most):
    if r.random() < r.nulls: return "NULL"
    n = r.randrange(most) * r.apart - r.shift
    if r.random() < r.odd: return r.choice(["'x%d'" % n, "'%d'" % n, "%d.5" % n, "%d.0" % n, "x'%02x'" % (abs(n) % 256), str(n * 10 ** 12), "''"])
    return "'%s%d'" % (r.word, n) if kind == "TEXT" else str(n)


def tables(r):
    r.nulls, r.odd, r.apart, r.shift = r.choice([0, 0.01, 0.3]), r.choice([0, 0, 0, 0.01, 0.2]), r.choice([1, 1, 3, 1000]), r.choice([0, 0, 50, 10 ** 6])
    r.word = r.choice(["k", "user name ", "mail.address.number.", "a.long.name.with.its.own.end.", ""])
    kind = r.choice(["INT", "INT", "INTEGER", "", "TEXT", "TEXT", "REAL", "TEXT COLLATE NOCASE"])
    other = kind if r.random() < 0.8 else r.choice(["INT", "", "TEXT"])
    most = r.choice([5, 300, 3000, 20000])
    a, b = r.choice([200, 5000, 9000]), r.choice([0, 50, 5000, 12000])
    rows = lambda name, f, n: ["INSERT INTO %s VALUES %s" % (name, ", ".join(f(i) for i in range(1, n + 1)))] if n else []
    out = ["CREATE TABLE a (id INTEGER PRIMARY KEY, k %s, x INT, s TEXT)" % kind, "CREATE TABLE b (id INTEGER PRIMARY KEY, k %s%s, x INT, aid INT, s TEXT)" % (other, "")]
    out += rows("a", lambda i: "(%d, %s, %d, 's%d')" % (i * r.choice([1, 1, 1]), value(r, kind.split(" ")[0], most), r.randrange(10), r.randrange(50)), a)
    out += rows("b", lambda i: "(%d, %s, %d, %s, 's%d')" % (i, value(r, other.split(" ")[0], most), r.randrange(10), "NULL" if r.random() < r.nulls else r.randrange(1, 2 * a), r.randrange(50)), b)
    for x in ("INDEX b_k ON b (k)", "INDEX b_a ON b (aid, x)", "INDEX a_k ON a (k)", "INDEX a_x ON a (x)"):
        if r.random() < 0.3: out.append("CREATE " + x)
    return out


def inside(r):
    return r.choice(["", "", "", "b.x = 3", "b.x < 7", "b.s = 's7'", "b.x IN (1, 2)", "b.id > 100", "b.k IS NOT NULL", "b.aid IS NOT NULL", "b.x > 100", "b.s LIKE 's1%'", "b.x + 1 = 4", "b.x = 1 OR b.s = 's3'", "b.x IN (SELECT x FROM a WHERE id < 5)"])


def link(r, a="a"):
    return r.choice(["b.k = %s.k", "b.aid = %s.id", "%s.id = b.aid", "%s.k = b.k", "b.id = %s.x", "b.aid = %s.x", "b.id = %s.id"]) % a


def term(r):
    w, k = inside(r), r.random()
    if k < 0.35:
        x, y = r.choice([("a.k", "k"), ("a.id", "aid"), ("a.id", "id"), ("a.x", "x"), ("a.k", "aid"), ("a.id", "k"), ("a.x", "aid"), ("a.id", "aid + 0")])
        return "%s %sIN (SELECT %s%s FROM b%s%s)" % (x, r.choice(["", "NOT "]), r.choice(["", "", "DISTINCT "]), y, " WHERE " + w if w else "", r.choice([""] * 9 + [" LIMIT 5"]) if False else "")
    on = link(r) + (" AND " + ("(%s)" % w if " OR " in w else w) if w else "")
    if k < 0.75:
        return "%sEXISTS (SELECT %s FROM b WHERE %s%s)" % (r.choice(["", "NOT "]), r.choice(["1", "*", "b.id", "NULL"]), on, r.choice(["", "", "", " LIMIT 1", " ORDER BY b.x"]))
    count = "(SELECT count(%s) FROM b WHERE %s)" % (r.choice(["*", "*", "1", "b.id", "b.k", "b.x", "DISTINCT b.id"]), on)
    test = r.choice(["%s = 0", "%s > 0", "%s >= 1", "%s <> 0", "0 < %s", "0 = %s", "%s < 1", "%s <= 0", "%s = 1", "%s > 1", "%s > 0.5", "%s = -1", "%s != 0.5", "%s <= 1", "%s IS 0"])
    return test % count


def per_row(r):
    """An aggregate of the partners for each row (subgroups.c)."""
    w = inside(r)
    on = link(r) + (" AND (%s)" % w if w else "")
    sub = "(SELECT %s FROM b WHERE %s)" % (r.choice(["count(*)", "count(*)", "sum(b.x)", "max(b.id)", "min(b.k)", "avg(b.x)", "count(DISTINCT b.x)", "coalesce(sum(b.x), -1)", "max(b.x) - min(b.x)"]), on)
    where = r.choice(["", "", "", " WHERE a.x < 4", " WHERE a.id BETWEEN 50 AND 3000"])
    k = r.random()
    if k < 0.4: return "SELECT a.id, %s AS n FROM a%s ORDER BY n%s, a.id LIMIT %d" % (sub, where, r.choice(["", " DESC", " DESC"]), r.choice([5, 50, 2000]))
    if k < 0.6: return "SELECT a.x, round(sum(%s), 4), count(*) FROM a%s GROUP BY a.x ORDER BY a.x" % (sub, where)
    if k < 0.8: return "SELECT count(*), sum(a.id) FROM a WHERE %s %s %s" % (sub, r.choice([">", "<", "=", "IS NOT", "<>"]), r.choice(["1", "3", "a.x", "2.5"]))
    return "SELECT a.id, %s FROM a%s ORDER BY a.id LIMIT %d" % (sub, where, r.choice([3, 4000]))


def query(r):
    k = r.random()
    if k < 0.15: return per_row(r)
    k = r.random()
    if k < 0.2:
        w = inside(r)
        frm = "a LEFT JOIN b ON %s%s" % (link(r), " AND (%s)" % w if w else "")
        conds = [r.choice(["b.id IS NULL", "b.id IS NULL", "b.k IS NULL", "b.aid IS NULL", "b.x IS NULL"])]
    else:
        frm, conds = "a", [term(r)]
    if r.random() < 0.4: conds.append(r.choice(["a.x = 3", "a.x < 4", "a.id BETWEEN 50 AND 3000", "a.id = 77", "a.s = 's9'", "a.k IS NOT NULL", "a.k = 7", term(r)]))
    r.shuffle(conds)
    w = " AND ".join("(%s)" % c if " OR " in c else c for c in conds)
    if len(conds) > 1 and "JOIN" not in frm and r.random() < 0.2: w = w.replace(" AND ", " OR ", 1)
    if "JOIN" not in frm and r.random() < 0.05: w = "NOT (%s)" % w
    shown = r.choice(["count(*)", "count(*), sum(a.id), min(a.k)", "count(*), sum(a.x)", "a.id, a.k", "a.x, count(*)", "a.s", "DISTINCT a.x"])
    if r.random() < 0.15:  # (by names that only a join has)
        shown, by = r.choice([("a.rowid AS r, a.k", " ORDER BY r"), ("a.id, b.x", " ORDER BY a.id, b.id"), ("count(*), count(b.id)", ""), ("a.x, count(*)", " GROUP BY a.x, b.s ORDER BY 1"), ("a.x AS y, max(a.rowid)", " GROUP BY y ORDER BY a.x"),
                              ("a.x, count(*)", " GROUP BY 1 HAVING max(b.x) IS NULL ORDER BY 1"), ("a.s, min(a.id)", " GROUP BY a.s HAVING count(*) > 3 ORDER BY min(a.rowid)")] if "JOIN" in frm else [("a.rowid AS r", " ORDER BY a.rowid"), ("a.x, max(rowid)", " GROUP BY 1 ORDER BY 1")])
        return "SELECT %s FROM %s WHERE %s%s" % (shown, frm, w, by)
    q = "SELECT %s FROM %s WHERE %s" % (shown, frm, w)
    if shown == "a.x, count(*)": q += " GROUP BY a.x"
    if "count(*)" not in shown or "GROUP" in q: q += " ORDER BY %s" % ("a.id" if shown in ("a.id, a.k", "a.s") else "a.x")
    if r.random() < 0.3: q += " LIMIT %d" % r.choice([1, 7, 50])
    return q


def change(r):
    n = r.randrange(1, 9000)
    return r.choice(["INSERT INTO b (k, x, aid, s) SELECT k, 3, id, 's7' FROM a WHERE id %% 97 = %d ORDER BY id" % (n % 97), "DELETE FROM b WHERE id %% 11 = %d" % (n % 11), "UPDATE b SET aid = aid + 1 WHERE x = %d" % (n % 10),
                     "UPDATE a SET k = NULL WHERE id = %d" % n, "DELETE FROM a WHERE %s AND id %% 5 = 1" % term(r).replace("a.", "a."), "UPDATE a SET x = x + 1 WHERE %s" % term(r), "DELETE FROM b WHERE NOT EXISTS (SELECT 1 FROM a WHERE a.id = b.aid)",
                     "DELETE FROM b WHERE aid IN (SELECT aid FROM b WHERE x = %d)" % (n % 10), "INSERT INTO b (k, x, aid) VALUES (NULL, 1, NULL)", "BEGIN", "ROLLBACK", "COMMIT"])


def main():
    total = bad = 0
    for seed in range(OPT.seed, OPT.seed + OPT.rounds):
        r = random.Random(seed)
        load = tables(r)
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in load + ["CREATE INDEX z1 ON b (k)", "CREATE INDEX z2 ON b (aid)", "CREATE INDEX z3 ON b (x)"]: db.execute(s)  # (else it takes minutes)
        qs, want = [], []
        for _ in range(60):
            s = change(r) if r.random() < 0.15 else query(r)
            try:
                got = [list(x) for x in db.execute(s)]
            except sqlite3.Error as e:
                if s in ("ROLLBACK", "COMMIT", "BEGIN"): continue
                got = str(e)
            qs.append(s)
            want.append(got)
        text = ";\n".join(load + qs) + ";\n"
        out = subprocess.run([OPT.bin, "--json"], input=text, capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(load) + len(qs):
            print("seed %d: %d answers to %d statements" % (seed, len(out), len(load) + len(qs)))
            bad += 1
            continue
        for q, w, line in zip(qs, want, out[len(load):]):
            a = json.loads(line)
            total += 1
            got = a.get("rows", [])
            if isinstance(w, str) != (not a["ok"]) or (a["ok"] and [["x" if isinstance(v, (dict, bytes)) else v for v in x] for x in got] != [["x" if isinstance(v, bytes) else v for v in x] for x in w]):
                bad += 1
                if bad <= 4: print("seed %d: %s;\n   got  %s\n   want %s" % (seed, q, str(got if a["ok"] else a)[:300], str(w)[:300]))
    print("%d statements, %d differ" % (total, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
