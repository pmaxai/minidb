#!/usr/bin/env python3
"""Exact searches in a fresh process on a table in the file, by the short codes
of its index (ivf_file_sure.c), or where there is none or it is no help by all
distances (filenear.c): every form whose answer must not miss a row
(1 - distance, a rounded one, other scores with it, ranges, groups, windows,
joins, filters) at the default recall target, on data whose clusters overlap
or not, of 64 to 200 dimensions, both metrics, with equal vectors, rows without
one, and rows that changed after the index was stored, against the same rows
without an index in one session.
usage: tools/probe_file_exact.py [--bin B] [--seed S] [--rounds N] [--queries N] [--rows N]"""
import argparse
import json
import os
import random
import subprocess
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Data:
    def __init__(self, r, rows):
        self.r, self.n = r, r.randint(max(8600, rows * 2 // 3), max(9000, rows)) # (from 8192 rows on the index has codes)
        self.dims = r.choice([64, 65, 96, 100, 128, 200])
        self.metric = r.choice(["cosine", "cosine", "l2"])
        self.shift = r.choice([0, 0, 0.5, 3]) if self.metric == "cosine" else r.choice([0, 0, 40])
        self.size = r.choice([1, 1, 0.01, 50]) if self.metric == "l2" else r.choice([1, 1, 7])
        self.spread = r.choice([0.1, 0.3, 0.6, 1, 2])
        self.middles = [[r.gauss(0, 1) for _ in range(self.dims)] for _ in range(r.choice([1, 7, 60, 400]))]
        self.docs = max(3, self.n // r.choice([2, 9, 60]))
        self.none = r.choice([0, 0, 0.002, 0.05])
        self.made = []

    def vec(self, near=None):
        r = self.r
        if self.made and r.random() < 0.02: return r.choice(self.made)
        m = r.choice(self.middles) if near is None else near
        v = "[%s]" % ",".join("%.4g" % ((x + r.gauss(0, self.spread) + self.shift) * self.size) for x in m)
        if len(self.made) < 60 and r.random() < 0.05: self.made.append(v)
        return v

    def sql(self):
        r = self.r
        out = ["CREATE TABLE d (id INTEGER PRIMARY KEY, name TEXT, ten INT, made INT)",
               "CREATE TABLE c (id INTEGER PRIMARY KEY, doc INT, pos INT, body TEXT, v VECTOR(%d))" % self.dims,
               "INSERT INTO d VALUES " + ",".join("(%d,'n%d',%d,%d)" % (i, i % 7, i % 5, i * 37 % 1000) for i in range(1, self.docs + 1))]
        for k in range(1, self.n + 1, 500):
            out.append("INSERT INTO c VALUES " + ",".join("(%d,%d,%d,'b%d',%s)" % (i, r.randint(1, self.docs), r.randint(0, 9), i % 90,
                       "NULL" if r.random() < self.none else "'%s'" % self.vec()) for i in range(k, min(self.n + 1, k + 500))))
        if r.random() < 0.5: out.append("CREATE INDEX c_doc ON c(doc)")
        self.index = r.random() < 0.65
        if self.index: out.append("CREATE VECTOR INDEX c_v ON c(v) METRIC %s%s" % (self.metric, r.choice(["", "", " USING ivf_est"])))
        return out

    def later(self):
        """changes in a second process: the stored index does not have them"""
        r = self.r
        if r.random() < 0.5: return []
        out = ["UPDATE c SET v = '%s' WHERE id = %d" % (self.vec(), r.randint(1, self.n)) for _ in range(r.randint(1, 4))]
        out.append("DELETE FROM c WHERE id %% %d = 5" % r.choice([400, 2000]))
        out.append("INSERT INTO c VALUES (%d, 1, 1, 'new', '%s')" % (self.n + 5, self.vec()))
        return out

    def query(self, far):
        r = self.r
        k = r.random()
        q = "'%s'" % (self.vec() if k < 0.6 else self.vec([r.gauss(0, 1) for _ in range(self.dims)]))
        if k > 0.9: q = "(SELECT v FROM c WHERE id = %d)" % r.randint(1, self.n)
        dist = "vec_distance_%s(c.v, %s)" % (self.metric, q)
        join = " JOIN d ON d.id = c.doc" if r.random() < 0.4 else ""
        w = r.choice([[], [], [], ["c.pos < 4"], ["c.pos = 2"], ["c.id > 100"], ["c.body = 'b7'"], ["c.v IS NOT NULL"]])
        if join: w = w + r.choice([[], ["d.ten = 2"], ["d.name <> 'n1'"]])
        lim = r.choice([1, 3, 10, 10, 60, 250])
        where = lambda more=(): " WHERE " + " AND ".join(list(w) + list(more)) if w or more else ""
        size = self.size if self.metric == "l2" else 1
        kind = r.randint(0, 10)
        if kind == 10:  # (rows without a distance last: all of them if the vector has no direction)
            if r.random() < 0.3: dist = "vec_distance_%s(c.v, vector('[%s]'))" % (self.metric, ",".join("0" * self.dims))
            return "SELECT c.id FROM c%s%s ORDER BY %s%s NULLS LAST, c.id LIMIT %d" % (join, where(["c.id < %d" % (self.n // 100)] if r.random() < 0.3 else []), dist, " + 0", lim)
        if kind <= 1: return "SELECT c.id, 1 - %s AS s FROM c%s%s ORDER BY s DESC, c.id LIMIT %d" % (dist, join, where(["c.v IS NOT NULL"]), lim)
        if kind == 2: return "SELECT c.id FROM c%s%s ORDER BY round(%s, 3), c.id LIMIT %d" % (join, where(["c.v IS NOT NULL"]), dist, lim)
        if kind == 3: return "SELECT c.id FROM c%s%s ORDER BY %s + %s, c.id LIMIT %d" % (join, where(), dist, "%g * d.made" % (size * 1e-4) if join else "%g * c.pos" % (size * 1e-3), lim)
        if kind <= 5:
            near = far * r.choice([0.5, 0.8, 1, 1.1, 1.3, 2]) if r.random() < 0.8 else far
            if r.random() < 0.35:  # (the first ones by something else)
                return "SELECT c.id FROM c%s%s %s LIMIT %d" % (join, where([r.choice(["%s <= %.9g", "%s BETWEEN 0 AND %.9g", "0 - %s > -%.9g"]) % (dist, near)]), r.choice(["ORDER BY c.id", "ORDER BY c.id DESC", "ORDER BY c.pos, c.id"]), lim)
            what = r.choice(["count(*), sum(c.id)", "c.id", "c.id, c.doc"])
            return "SELECT %s FROM c%s%s%s" % (what, join, where(["%s %s %.9g" % (dist, r.choice(["<", "<="]), near)]), "" if "count" in what else " ORDER BY c.id")
        if kind == 6: return "SELECT c.doc, min(%s) AS m FROM c%s%s GROUP BY c.doc ORDER BY m, c.doc LIMIT %d" % (dist, join, where(["c.v IS NOT NULL"]), lim)
        if kind == 7:
            return "SELECT * FROM (SELECT c.id, row_number() OVER (PARTITION BY c.doc ORDER BY %s, c.id) AS n, %s AS s FROM c%s%s) WHERE n <= 2 ORDER BY s, id LIMIT %d" % (dist, dist, join, where(["c.v IS NOT NULL"]), lim)
        if kind == 8: return "SELECT c.id, c.pos FROM c%s%s ORDER BY 2 * %s * (CASE c.pos WHEN 0 THEN 0.95 ELSE 1 END), c.id LIMIT %d" % (join, where(["c.v IS NOT NULL"]), dist, lim)
        return "SELECT c.id FROM c%s%s ORDER BY -%s DESC, c.id LIMIT %d OFFSET 3" % (join, where(["c.v IS NOT NULL"]), dist, lim)


def run(bin, db, sql, plan=False):
    p = subprocess.run([bin, "--json"] + ([db] if db else []), input="".join(s + ";\n" for s in sql), capture_output=True, text=True)
    if p.returncode: return [{"error": "exit %d %s" % (p.returncode, p.stderr[-300:])}]
    return [json.loads(x) for x in p.stdout.splitlines()]


def close(a, b):
    if a.get("error") or b.get("error"): return bool(a.get("error")) == bool(b.get("error"))
    a, b = a.get("rows", []), b.get("rows", [])
    return len(a) == len(b) and all(x == y or (isinstance(x, float) and abs(x - y) < 1e-9) for p, q in zip(a, b) for x, y in zip(p, q))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--queries", type=int, default=40)
    ap.add_argument("--rows", type=int, default=14000)
    ap.add_argument("--show", action="store_true", help="the plans")
    a = ap.parse_args()
    bad = asked = through = passes = 0
    for k in range(a.rounds):
        r = random.Random("%d/%d" % (a.seed, k))
        d = Data(r, a.rows)
        with tempfile.TemporaryDirectory() as tmp:
            db = os.path.join(tmp, "x.db")
            for part in (d.sql(), d.later()):
                for x in run(a.bin, db, part) if part else []:
                    if x.get("error"): raise SystemExit("set up: %s" % x)
            probe = "vec_distance_%s(v, '%s')" % (d.metric, d.vec())
            fars = [x[0] for x in run(a.bin, db, ["SELECT %s FROM c WHERE v IS NOT NULL ORDER BY 1 LIMIT 300" % probe])[0]["rows"]]
            qs = [d.query(r.choice(fars)) for _ in range(a.queries)]
            flat = os.path.join(tmp, "flat.db")
            with open(db, "rb") as f, open(flat, "wb") as g: g.write(f.read())
            warm = ["BEGIN"] + ["DELETE FROM %s WHERE EXISTS (SELECT 1 FROM sqlite_master WHERE 0)" % t for t in "cd"] + ["COMMIT"]  # (all rows into memory)
            want = run(a.bin, flat, ["DROP INDEX IF EXISTS c_v"] + warm + qs)[1 + len(warm):]
            for q, w in zip(qs, want):
                got = run(a.bin, db, [q])[0]
                asked += 1
                note = run(a.bin, db, ["EXPLAIN QUERY PLAN " + q])[0]
                if a.show: print(note["rows"][-3:], q[:60], q[-90:])
                through += "USING VECTOR INDEX" in json.dumps(note)
                passes += "exact distances of all rows" in json.dumps(note) or "OF A VECTOR: all distances" in json.dumps(note)
                if not close(got, w):
                    bad += 1
                    print("DIFFERENT (seed %d round %d, %d rows, %d dims, %s): %s\n  want %s\n  got  %s" % (a.seed, k, d.n, d.dims, d.metric, q[:200] + " ... " + q[-160:], str(w)[:300], str(got)[:300]))
    print("%d queries, %d through the stored index, %d by a pass over the file, %d differ" % (asked, through, passes, bad))
    raise SystemExit(bad > 0)


if __name__ == "__main__":
    main()
