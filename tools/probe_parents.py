#!/usr/bin/env python3
"""Rows of one table with sums of their rows in another, SELECT p.id, p.name, count(c.id),
sum(c.v) FROM p LEFT JOIN c ON c.fk = p.id GROUP BY p.id (joingroups.c join_groups_parents: the
other table is grouped first, then each row of p looks its group up): keys that are integers,
REALs, texts, NULL or far apart, by the primary key, a UNIQUE column or any other one, rows
without partners, all aggregates, conditions on both tables, HAVING, ORDER BY … LIMIT. In one
process with changes to both tables in between, and each query in a process of its own on a file.
Also chains, p LEFT JOIN c LEFT JOIN d ON d.cid = c.id, with a table looked up beside them.
Against sqlite3.

  tools/probe_parents.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def setup(r):
    np, nc = r.choice([6, 300, 5000, 9000]), r.choice([5000, 12000, 30000])
    kind = r.choice(["INT", "INT", "INTEGER", "REAL", "NUMERIC", "TEXT", "TEXT", "TEXT COLLATE NOCASE", ""])
    other = kind if r.random() < 0.8 else r.choice(["INT", "TEXT", "REAL", ""])
    step, odd, null = r.choice([1, 1, 7, 10 ** 9]), r.choice([0, 0, 0.02]), r.choice([0, 0.05])
    text = "TEXT" in kind

    def val(i):
        if r.random() < odd: return r.choice(["%d.5" % i, "%d.0" % i, "'%d'" % i, "'%d.0'" % i, "x'%02x'" % (i % 256), "'K%d'" % i])
        return "'k%d'" % i if text else str(i * step)
    norowid = r.random() < 0.25
    pk = "id INTEGER PRIMARY KEY" if not norowid else r.choice(["id INT NOT NULL PRIMARY KEY", "id TEXT NOT NULL PRIMARY KEY", "id INTEGER PRIMARY KEY"])
    ps = "'p%d'" if "TEXT" in pk else "%d"
    out = ["CREATE TABLE p (%s, code %s%s, name TEXT, g INT, x REAL)%s" % (pk, kind, r.choice(["", " UNIQUE", " NOT NULL UNIQUE"]) if not odd and not null else "", " WITHOUT ROWID" if norowid else ""),
           "CREATE TABLE c (id INTEGER PRIMARY KEY, fk %s, pid %s, v INT, m, w TEXT, r REAL)" % (other, "TEXT" if "TEXT" in pk else "INT")]
    ps_ = lambda i: ps % i
    many = lambda t, rows: ["INSERT INTO %s VALUES %s" % (t, ", ".join(rows[i:i + 2000])) for i in range(0, len(rows), 2000)]
    gap = r.choice([1, 1, 3, 10 ** 6]) if "TEXT" not in pk else 1
    out += many("p", ["(%s, %s, 'name %d', %d, %.2f)" % (ps_(i * gap), "NULL" if r.random() < null else val(i), i % 50, i % 7, r.random() * 9) for i in range(1, np + 1)])
    out += many("c", ["(%d, %s, %s, %d, %s, 'w%d', %.2f)" % (i, "NULL" if r.random() < 0.05 else val(r.randint(1, np + 5)), "NULL" if r.random() < 0.05 else ps_(r.randint(1, np + 5) * gap), r.randrange(20),
                                                             r.choice(["1", "2.5", "'t'", "NULL", "7"]), r.randrange(40), r.randrange(1000) / 4) for i in range(1, nc + 1)])
    nd, nq = r.choice([0, 5000, 20000]), r.choice([5, 400])
    out += ["CREATE TABLE d (id INTEGER PRIMARY KEY, cid INT, qid INT, n INT, w TEXT)", "CREATE TABLE q (id INTEGER PRIMARY KEY, price REAL, kind TEXT)"]
    out += many("d", ["(%d, %s, %s, %d, 'w%d')" % (i, "NULL" if r.random() < 0.05 else r.randint(1, nc + 9), "NULL" if r.random() < 0.05 else r.randint(1, nq + 2), r.randrange(9), r.randrange(30)) for i in range(1, nd + 1)])
    out += many("q", ["(%d, %d.5, 'k%d')" % (i, r.randrange(30), i % 5) for i in range(1, nq + 1)])
    if r.random() < 0.5: out.append("CREATE INDEX d_c ON d (cid)")
    out += [x for x in ("CREATE INDEX c_f ON c (fk)", "CREATE INDEX c_p ON c (pid, v)", "CREATE INDEX p_g ON p (g)", "CREATE INDEX p_c ON p (code)") if r.random() < 0.4]
    return out, ps_, gap, np, nc


CHANGES = ["UPDATE c SET v = v + 1 WHERE id %% 97 = %d", "DELETE FROM c WHERE id %% 211 = %d", "UPDATE p SET name = 'new' WHERE g = %d", "INSERT INTO c (fk, pid, v, w, r) SELECT fk, pid, v, w, r FROM c WHERE id < %d", "UPDATE c SET fk = NULL WHERE id %% 301 = %d",
           "DELETE FROM p WHERE g = 3 AND name = 'name %d'", "UPDATE c SET pid = (SELECT min(id) FROM p) WHERE id %% 401 = %d", "UPDATE d SET n = n + 1, cid = cid + 1 WHERE id %% 77 = %d", "DELETE FROM d WHERE id %% 101 = %d", "UPDATE q SET price = 3 WHERE id %% 9 = %d"]


def chain(r, key):
    """Three or four tables."""
    beside = r.random() < 0.4
    j = lambda: "LEFT JOIN" if r.random() < 0.9 else "JOIN"
    frm = "p %s c ON %s%s %s d ON d.cid = c.id%s" % (j(), r.choice(["c.pid = p.id", "c.pid = p.id", "c.fk = p.code"]), r.choice(["", "", " AND c.v > 4", " AND p.g < 4", " AND c.w <> 'w3'"]), j(), r.choice(["", "", " AND d.n > 2", " AND d.w > c.w", " AND d.n < p.g"]))
    if beside: frm += " %s q ON %s" % (j(), r.choice(["q.id = d.qid", "q.id = d.qid", "d.qid = q.id AND q.price > 9", "q.id = c.v", "q.id = coalesce(d.qid, 3)"]))
    aggs = ["sum(d.n)", "count(d.id)", "max(d.w)", "min(d.n)", "avg(d.n)", "total(d.n)", "count(DISTINCT d.qid)", "sum(d.n * 2 + 1)", "sum(d.n) FILTER (WHERE d.n > 3)"]
    if r.random() < 0.25: aggs += ["count(*)", "sum(coalesce(d.n, 1))", "count(c.id)", "sum(c.v)", "count(DISTINCT c.id)", "sum(d.n + c.v)", "count(1)", "sum(d.n IS NULL)"]
    if beside: aggs += ["sum(d.n * q.price)", "max(q.kind)", "count(q.id)", "sum(coalesce(q.price, 1) * d.n)", "sum(coalesce(q.price, 1))"]
    a = r.sample(aggs, r.choice([1, 1, 2]))
    group = r.choice(["p.id", "p.id", "p.id", "p.id, p.name", "p.name, p.id", "p.name", "c.id", "p.id, c.v"])
    more = r.sample(["p.name", "p.g", "p.x * 2"], r.choice([0, 1])) if "p.id" in group else []
    w = " WHERE " + r.choice(["p.g < 5", "p.x > 1", "p.id > %s" % key(9), "d.n > 3", "c.v > 3", "p.g = 2", "d.id IS NULL"]) if r.random() < 0.3 else ""
    h = " HAVING " + r.choice([a[0] + " IS NULL", a[0] + " > 4", "count(d.id) = 0"]) if r.random() < 0.2 else ""
    n = len(group.split(", "))
    all_ = ", ".join(str(i + 1) for i in range(n))
    o = r.choice(["", "", " ORDER BY %d%s, %s%s" % (n + len(more) + 1, r.choice(["", " DESC"]), all_, r.choice(["", " LIMIT 10", " LIMIT 200 OFFSET 3"]))])
    return "SELECT %s FROM %s%s GROUP BY %s%s%s" % (", ".join(group.split(", ") + more + a), frm, w, group, h, o), bool(o)


def query(r, key):
    if r.random() < 0.35: return chain(r, key)
    on = r.choice(["c.pid = p.id", "c.pid = p.id", "p.id = c.pid", "c.fk = p.code", "p.code = c.fk"])
    own = ["c.v > 4", "c.w <> 'w3'", "c.id > 700", "c.m IS NOT NULL"]
    of_p = ["p.g < 5", "p.x > 1", "p.name <> 'name 7'", "p.id IS NOT NULL", "p.id > %s" % key(9), "p.g = 2", "p.code IS NOT NULL"] + (["p.id % 3 > 0"] if key(1) == "1" else [])
    if r.random() < 0.25: on += " AND " + r.choice(own)
    if r.random() < 0.05: on += " AND " + r.choice(of_p)
    aggs = r.sample(["count(*)", "count(c.id)", "count(c.m)", "sum(c.v)", "sum(c.r)", "avg(c.v)", "total(c.r)", "min(c.w)", "max(c.r)", "max(c.m)", "min(c.m)", "count(1)", "count(DISTINCT c.v)", "sum(DISTINCT c.v)", "count(*) FILTER (WHERE c.v > 9)", "sum(c.v * 2)", "coalesce(sum(c.v), 0)", "max(c.r) - min(c.r)", "sum(1)",
                     "count(DISTINCT c.w)", "sum(c.v) FILTER (WHERE c.v > 3)", "sum(p.g)"] if r.random() < 0.2 else ["count(*)", "count(c.id)", "count(c.m)", "sum(c.v)", "sum(c.r)", "avg(c.v)", "total(c.r)", "min(c.w)", "max(c.r)", "max(c.m)", "coalesce(sum(c.v), 0)"], r.choice([1, 1, 2, 3]))
    group = r.choice(["p.id", "p.id", "p.id", "p.id, p.name", "p.g, p.id", "p.rowid", "p.code", "p.code", "p.id, c.w", "p.g"])
    if "rowid" in group and key(1) != "1": group = "p.id"
    more = r.sample(["p.name", "p.g", "p.x", "p.code", "upper(p.name)", "p.x * 2"], r.choice([0, 1, 1, 2])) if group.startswith("p.id") or group == "p.g, p.id" else []
    cols = group.split(", ") + more + aggs
    w = " WHERE " + r.choice(of_p + of_p + own + ["c.id IS NULL"]) if r.random() < 0.4 else ""
    if w and r.random() < 0.2: w += " AND " + r.choice(of_p)
    h = " HAVING " + r.choice(["count(c.id) = 0", "count(*) > 2", aggs[0] + " IS NOT NULL", aggs[0] + " > 5", "p.id IS NOT NULL" if "p.id" in group else "count(*) < 4"]) if r.random() < 0.3 else ""
    n = len(group.split(", "))
    all_ = ", ".join(str(i + 1) for i in range(n))
    k = r.random()
    o = "" if k < 0.3 else " ORDER BY " + (all_ if k < 0.4 else "%d%s, %s" % (len(cols) - r.randrange(len(aggs)), r.choice(["", " DESC"]), all_))
    if o and r.random() < 0.6: o += " LIMIT %d%s" % (r.choice([1, 10, 300]), r.choice(["", "", " OFFSET 5"]))
    return "SELECT %s FROM p %s c ON %s%s GROUP BY %s%s%s" % (", ".join(cols), r.choice(["LEFT JOIN", "LEFT JOIN", "JOIN"]), on, w, group, h, o), bool(o)


def norm(rows, sort):
    out = [[float("%.9g" % x) if isinstance(x, float) else x.hex().upper() if isinstance(x, bytes) else x["blob"].upper() if isinstance(x, dict) else x for x in row] for row in rows]
    return sorted(out, key=repr) if sort else out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--queries", type=int, default=50)
    a = ap.parse_args()
    asked = bad = both = 0
    for n in range(a.rounds):
        r = random.Random(a.seed * 1000 + n)
        load, key, gap, _, _ = setup(r)
        lite = sqlite3.connect(":memory:", isolation_level=None)
        for s in load: lite.execute(s)
        script, want, asks = list(load), [], []
        for i in range(a.queries):
            if i % 5 == 4:
                s = r.choice(CHANGES) % r.randrange(90)
                lite.execute(s)
                script.append(s)
            q, ordered = query(r, lambda k: key(k * gap))
            if "WITHOUT ROWID" in load[0]: q = q.replace("p.rowid", "p.id")
            try:
                x = norm(lite.execute(q).fetchall(), not ordered)
            except sqlite3.Error:
                x = None
            asks.append((q, ordered, x))
            script.append(q)
        with tempfile.TemporaryDirectory() as tmp:
            db = os.path.join(tmp, "p.db")
            out = [json.loads(x) for x in subprocess.run([a.bin, "--json", db], input=";\n".join(script) + ";\n", capture_output=True, text=True).stdout.splitlines()]
            got = [o for s, o in zip(script, out) if s.startswith("SELECT")]
            last = max([i for i, s in enumerate(script) if not s.startswith("SELECT")] + [0])
            later = [q for q in script[last + 1:]]  # (what the file has now)
            for i, (q, ordered, x) in enumerate(asks):
                ways = [("in memory", got[i] if i < len(got) else {"ok": False, "error": "no answer"})]
                if q in later or i >= len(asks) - 12:
                    x2 = norm(lite.execute(q).fetchall(), not ordered) if x is not None else None
                    line = subprocess.run([a.bin, "--json", db], input=q + ";\n", capture_output=True, text=True).stdout.splitlines()
                    ways.append(("a new process", json.loads(line[0]) if line else {"ok": False, "error": "no answer"}))
                for k, (how, g) in enumerate(ways):
                    asked += 1
                    w = x2 if k else x
                    if not g["ok"] and w is None:
                        both += 1
                        continue
                    if g["ok"] and w is not None and norm(g["rows"], not ordered) == w: continue
                    bad += 1
                    if bad <= 6: print("seed %d round %d, %s: %s\n  minidb %s\n  sqlite %s" % (a.seed, n, how, q, str(g.get("rows", g))[:300], str(w)[:300]))
    print("%d queries, %d fail in both, %d differ" % (asked, both, bad))
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
