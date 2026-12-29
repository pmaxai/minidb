#!/usr/bin/env python3
"""Vector searches through the index stored in the file, against exact scans.

Random tables with vector indexes (cosine and l2, clustered or not, sizes
around the limits), changed by several processes (inserts, updates of the
vector or of other columns, deletes, REPLACE, whole-table updates,
transactions, branches, ALTER, dropped and new indexes). After every few
changes fresh processes search (half of the tables have rows without a
vector or with a zero one): with the index as stored, with the table
read first (the index is then made from the stored one), and without any
index (max(d, d) for the distance d); the answers must be equal. PRAGMA
integrity_check must be ok.

  tools/probe_vec_cold.py [--bin ./minidb] [--rounds N] [--seed N]
"""
import argparse
import json
import os
import random
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run(binary, db, sql):
    p = subprocess.run([binary, "--json", db], input=(";\n".join(sql) + ";\n").encode(), stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE)
    out = p.stdout.decode(errors="replace").split("\n")[:-1]
    if p.returncode or len(out) != len(sql):
        print(f"exit code {p.returncode}, {len(out)} answers for {len(sql)}: {p.stderr.decode()[-2500:]}")
        sys.exit(1)
    return [json.loads(x) for x in out]


class Round:
    def __init__(self, r, binary, db):
        self.r, self.bin, self.db = r, binary, db
        self.dims = r.choice([2, 3, 8, 32, 64])
        self.k = r.choice([1, 40, 40, 200])
        self.centers = [[r.gauss(0, 1) for _ in range(self.dims)] for _ in range(self.k)]
        self.spread = r.choice([0.002, 0.002, 0.01, 0.01, 0.05, 0.5])
        self.metric = r.choice(["cosine", "l2"])
        self.next = 1
        self.gaps = r.choice([0, 0, 0.002, 0.3])

    def vec(self, stored=True):
        r = self.r
        if stored and r.random() < self.gaps:
            return "NULL" if r.random() < 0.8 or self.metric == "l2" else f"vector('{json.dumps([0] * self.dims)}')"
        if not stored and r.random() < 0.05:
            return f"vector('{json.dumps([0] * self.dims)}')"
        c = r.choice(self.centers)
        digits = r.choice([1, 4, 4, 4])
        v = [round(x + r.gauss(0, self.spread), digits) for x in c]
        if not any(v):
            v[0] = 1
        return "vector('" + json.dumps(v) + "')"

    def rows(self, n, first=None):
        out = []
        for i in range(n):
            if first is None:
                out.append(f"({self.next}, {self.r.randint(0, 20)}, {self.vec()})")
                self.next += 1
            else:
                out.append(f"({first + i}, 21, {self.vec()})")
        return ", ".join(out)

    def change(self):
        r = self.r
        k = r.random()
        i = r.randint(1, max(1, self.next - 1))
        if k < 0.3:
            return f"INSERT INTO t VALUES {self.rows(r.choice([1, 3, 200, 1500]))}"
        if k < 0.45:
            return f"UPDATE t SET e = {self.vec()} WHERE id BETWEEN {i} AND {i + r.choice([0, 3, 300])}"
        if k < 0.55:
            return f"UPDATE t SET c = c + 1 WHERE id % {r.choice([1, 2, 50, 1000])} = 0"
        if k < 0.7:
            return f"DELETE FROM t WHERE id BETWEEN {i} AND {i + r.choice([0, 2, 400, 3000])}"
        if k < 0.78:
            return f"INSERT OR REPLACE INTO t VALUES {self.rows(r.choice([1, 20]), i)}"
        if k < 0.8:
            return f"INSERT INTO t VALUES ({self.next + 10 ** 6}, NULL, NULL)"
        if k < 0.82:
            return "DELETE FROM t WHERE e IS NULL"
        if k < 0.85:
            return r.choice(["DROP INDEX tv", f"CREATE VECTOR INDEX tv ON t (e) METRIC {self.metric}"])
        if k < 0.88:
            return r.choice(["ALTER TABLE t RENAME TO t2", "ALTER TABLE t2 RENAME TO t"])
        if k < 0.9:
            return f"CREATE BRANCH b{r.randint(1, 3)}"
        if k < 0.93:
            return r.choice([f"USE BRANCH b{r.randint(1, 3)}", "USE BRANCH main", f"DROP BRANCH b{r.randint(1, 3)}"])
        if k < 0.97:
            return r.choice(["BEGIN", "COMMIT", "ROLLBACK"])
        return self.query()[0]

    def within(self):
        """The rows within a distance: random ones, and that of a row of the table."""
        r = self.r
        q = self.vec(False)
        d = f"vec_distance_{self.metric}(e, {q})"
        near = self.spread * self.dims ** 0.5 * r.choice([0.3, 1, 1, 2, 4, 20])
        cap = repr(near if self.metric == "l2" else near * near / 2)
        if r.random() < 0.4:
            cap = f"(SELECT max({d}, {d}) FROM t WHERE e IS NOT NULL ORDER BY 1 LIMIT 1 OFFSET {r.choice([0, 3, 30, 100])})"
        cols = r.choice(["count(*)", "id, c", "c, count(*)", f"id, round({d}, 5)"])
        test = r.choice(["{} < " + cap, "{} <= " + cap, "{} <= " + cap, cap + " > {}", "1 - {} > 1 - " + cap])
        more = r.choice(["", "", " AND c < 15", " AND id > 100", " AND e IS NOT NULL", " AND c IN (SELECT 3 UNION SELECT 21)"])
        tail = " GROUP BY c ORDER BY c" if cols.startswith("c,") else "" if cols[0] == "c" else r.choice([" ORDER BY id", " ORDER BY c, id LIMIT 7"])
        sql = f"SELECT {cols} FROM t WHERE {{}}{more}{tail}"
        if r.random() < 0.3:
            sql = r.choice(["SELECT a.id, b.id, b.c FROM t b JOIN t a ON a.id = b.id + 1 WHERE {} ORDER BY b.id",
                            "SELECT a.id, b.id FROM t b LEFT JOIN t a ON a.id = b.id - 3 AND a.c > 9 WHERE {} ORDER BY b.id",
                            "SELECT a.id, b.id, a.c FROM t a LEFT JOIN t b ON a.id = b.id AND {} WHERE a.id BETWEEN 5 AND 900 ORDER BY a.id",
                            "SELECT a.id FROM t a WHERE a.id < 3000 AND EXISTS (SELECT 1 FROM t b WHERE b.id = a.id + 1 AND {}) ORDER BY a.id",
                            "SELECT a.id, a.c FROM t a WHERE a.id IN (SELECT b.id + 1 FROM t b WHERE {}) ORDER BY a.id"])
            test, d = test.replace("(e,", "(b.e,") if "SELECT" not in test else test, d.replace("(e,", "(b.e,")
        return tuple(sql.format(test.format(x)) for x in (d, f"max({d}, {d})"))

    def query(self):
        r = self.r
        if r.random() < 0.35:
            return self.within()
        d = f"vec_distance_{self.metric}(e, {self.vec(False)})"
        cols = r.choice(["id", "id, c", "*", f"id, round({d}, 5)"])
        where = r.choice(["", "", "", " WHERE e IS NOT NULL", " WHERE e IS NOT NULL", " WHERE e IS NOT NULL AND c < 15", " WHERE c < 15", " WHERE c = 3", " WHERE id > 100 OR c = 1", " WHERE id < 0"])
        lim = r.choice([1, 3, 10, 50])
        tail = f" LIMIT {lim}" + r.choice(["", "", f" OFFSET {r.randint(1, 5)}"])
        second = r.choice(["", ", id DESC", ", c"])
        order = r.choice(["{}", "{}", "{}", "{} NULLS LAST", "1 - {} DESC", "{} DESC"])
        return tuple(f"SELECT {cols} FROM t{where} ORDER BY {order.format(x)}{second}{tail}" for x in (d, f"max({d}, {d})"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=12)
    ap.add_argument("--steps", type=int, default=14)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    bad = total = through = 0
    with tempfile.TemporaryDirectory() as tmp:
        for seed in range(a.seed, a.seed + a.rounds):
            r = random.Random(seed)
            db = os.path.join(tmp, "x.db")
            if os.path.exists(db):
                os.unlink(db)
            R = Round(r, a.bin, db)
            method = r.choice(["ivf", "ivf_est", "ivf_est", "ivf_probe"])
            first = [f"CREATE TABLE t (id INTEGER PRIMARY KEY, c INTEGER, e VECTOR({R.dims}))"]
            index = f"CREATE VECTOR INDEX tv ON t (e) METRIC {R.metric} USING {method}"
            load = [f"INSERT INTO t VALUES {R.rows(2000)}" for _ in range(r.randint(2, 6))]
            out = run(a.bin, db, ["PRAGMA vector_recall = 1"] + first + (load + [index] if r.random() < 0.6 else [index] + load))
            if not all(x["ok"] for x in out):
                print(f"seed {seed}: setup {[x for x in out if not x['ok']]}")
                return 1
            for step in range(a.steps):
                branch = r.choice(["main", "main", "b1", "b2"])
                for _ in range(r.randint(0, 3)):
                    run(a.bin, db, [f"USE BRANCH {branch}"] + [R.change() for _ in range(r.choice([1, 1, 4]))])
                qs = [R.query() for _ in range(3)]
                pre = ["PRAGMA vector_recall = 1", f"USE BRANCH {branch}", "SELECT count(*) FROM t"]
                cold = run(a.bin, db, pre + [q for q, _ in qs])
                exact = run(a.bin, db, pre + [q for _, q in qs])
                warm = run(a.bin, db, pre + ["SELECT max(c) FROM t WHERE c < 0"] * 2 + [q for q, _ in qs])
                note = run(a.bin, db, pre + ["EXPLAIN QUERY PLAN " + qs[0][0], "PRAGMA integrity_check"])
                through += "USING VECTOR INDEX" in json.dumps(note[len(pre)])
                if note[-1].get("rows") != [["ok"]]:
                    print(f"seed {seed} step {step}: integrity_check {str(note[-1])[:500]}")
                    bad += 1
                for i, (q, _) in enumerate(qs):
                    total += 1
                    x, y, z = cold[len(pre) + i], exact[len(pre) + i], warm[len(pre) + 2 + i]
                    if x.get("rows") != y.get("rows") or z.get("rows") != y.get("rows"):
                        bad += 1
                        print(f"seed {seed} step {step} ({branch}): {q[:300]}\n  cold  {str(x)[:300]}\n  warm  {str(z)[:300]}\n"
                              f"  exact {str(y)[:300]}")
    print(f"{total} queries ({through} of {total // 3} plans through the index), {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
