#!/usr/bin/env python3
"""Correlated subqueries that run for many outer rows (select.c run_again:
from the second run on they use what the first one bound, and an arena that
is let go of after each run), against sqlite3: scalar ones, EXISTS and IN
with joins, groups, HAVING, DISTINCT, windows, ORDER BY and LIMIT (which may
depend on the outer row), subqueries inside them, texts made in a run; and
UPDATE and DELETE with them, also of the table they read.

  python3 tools/probe_rerun.py [--bin ./minidb-check] [--seed N] [--n 300]
Use the checking build: it reports memory used after its run."""
import argparse, json, random, sqlite3, subprocess, sys

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb-check")
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--n", type=int, default=300)
ap.add_argument("--rows", type=int, default=60)
a = ap.parse_args()
R = random.Random(a.seed)
pick = R.choice


def setup():
    n = a.rows
    s = ["CREATE TABLE o(id INTEGER PRIMARY KEY, k INT, x INT, t TEXT, r REAL, j TEXT);",
         "CREATE TABLE p(id INTEGER PRIMARY KEY, k INT, y INT, s TEXT COLLATE %s, r REAL);" % pick(["BINARY", "NOCASE"]),
         "CREATE TABLE q(id INTEGER PRIMARY KEY, y INT, n TEXT, k INT);"]
    word = lambda: pick(["'a'", "'B'", "'b'", "'abc'", "'Abd'", "'xyz long enough to be kept apart'", "''", "NULL", "'a%'", "'12'"])
    num = lambda m: pick(["NULL"] + [str(R.randrange(m))] * 9)
    arr = lambda: pick(["NULL", "'[]'", "'{\"a\": 3, \"b\": \"x\"}'"] + ["'[%s]'" % ", ".join(pick(["%d" % R.randrange(12), '"a"', '"abc"', "null", "1.5", "[1, 2]"]) for _ in range(R.randrange(1, 5))) for _ in range(5)])
    for t, cols in (("o", 4), ("p", 4), ("q", 3)):
        rows = []
        for i in range(n if t != "q" else n // 3):
            v = [str(i + 1)]
            if t == "q":
                v += [num(12), word(), num(20)]
            else:
                v += [num(20), num(12), word(), pick(["NULL", "0.5", "1.25", "%d.0" % R.randrange(9), "3.75"])]
            if t == "o": v.append(arr())
            rows.append("(" + ", ".join(v) + ")")
        s.append("INSERT INTO %s VALUES %s;" % (t, ", ".join(rows)))
    for ix in R.sample(["p(k)", "p(k, y)", "p(y)", "p(s)", "p(r)", "q(y)", "q(k, n)", "p(y) WHERE k > 3", "p(lower(s))"], R.randrange(0, 5)):
        s.append("CREATE INDEX i%d ON %s;" % (len(s), ix))
    s.append("CREATE VIEW v AS SELECT k AS id, k, count(*) + min(id) AS y, max(s COLLATE BINARY) AS s FROM p WHERE k NOT NULL GROUP BY k;")
    s.append("CREATE VIEW w AS SELECT id, k, y, s FROM p WHERE y > 2;")
    return s


SAME = ["v", "w", "(SELECT k AS id, k, max(y) AS y, min(s COLLATE BINARY) AS s FROM p WHERE k > 1 GROUP BY k)", "(SELECT DISTINCT k AS id, k, k % 7 AS y, 'a' AS s FROM p WHERE k NOT NULL)"]


class Q:
    """One subquery: its tables' aliases and those outside."""

    def __init__(self, outer, depth):
        self.outer, self.depth = outer, depth
        self.tag = "%s%d" % (pick("uvw"), R.randrange(1000))
        two = R.random() < 0.4
        self.a = [("p", self.tag + "p")] + ([("q", self.tag + "q")] if two else [])
        if not two and R.random() < 0.2:
            self.a = [("q", self.tag + "q")]
        # (an UPDATE of p: whether SQLite reads such a one again after each change depends on its plan)
        same = self.a[0][0] == "p" and ("p", "p") not in outer and R.random() < 0.25
        self.frm = "%s %s" % (pick(SAME) if same else self.a[0][0], self.a[0][1])
        if two:
            on = pick(["{1}.y = {0}.y", "{1}.k = {0}.k", "{1}.id = {0}.y", "{1}.y = {0}.y AND {1}.n <> {0}.s", "{1}.y > {0}.y",
                       "{1}.id = (SELECT max(z.id) FROM q z WHERE z.y = {0}.y)", "{1}.id = (SELECT z.y FROM p z WHERE z.k = {0}.k AND z.y > 1 ORDER BY z.id DESC LIMIT 1)"]).format(self.a[0][1], self.a[1][1])
            if R.random() < 0.4:
                on = on + " AND " + self.cond_outer(self.a[1])
            self.frm += " %s JOIN %s %s ON %s" % (pick(["", "LEFT", ""]), self.a[1][0], self.a[1][1], on)

    def col(self, x=None, kind=None):
        t, al = x or pick(self.a)
        num = {"o": ["id", "k", "x"], "p": ["id", "k", "y"], "q": ["id", "y", "k"]}[t]
        txt = {"o": ["t"], "p": ["s"], "q": ["n"]}[t]
        return al + "." + pick(num if kind == "n" else txt if kind == "t" else num + txt)

    def out(self, kind=None):
        return self.col(pick(self.outer), kind)

    def cond_outer(self, x=None):
        c, o = self.col(x, "n"), self.out("n")
        return pick(["%s = %s", "%s = %s", "%s = %s", "%s >= %s", "%s < %s + 3", "%s BETWEEN %s - 2 AND 9", "%s <> %s", "%s IN (1, %s, 5)", "%s = %s + 1", "%s IS %s"]) % (c, o)

    def term(self):
        k = R.randrange(12)
        if k < 5: return self.cond_outer()
        if k == 5: return "%s || %s <> %s" % (self.col(kind="t"), self.out("t"), self.col(kind="t"))
        if k == 6: return "%s LIKE %s || '%%'" % (self.col(kind="t"), self.out("t"))
        if k == 7: return "upper(%s) = upper(%s)" % (self.col(kind="t"), self.out("t"))
        if k == 8: return "(%s OR %s)" % (self.cond_outer(), self.cond_outer())
        if k == 9 and self.depth < 2: return sub_pred(self.outer + self.a, self.depth + 1)
        if k == 10: return "%s > %d" % (self.col(kind="n"), R.randrange(9))
        return "%s = %s" % (self.col(kind="t"), self.out("t"))

    def where(self):
        t = [self.term() for _ in range(R.randrange(1, 4))]
        return " WHERE " + " AND ".join(t)

    def value(self):
        k = R.randrange(9)
        if k < 3: return self.col()
        if k == 3: return "%s || '-' || %s" % (self.col(kind="t"), self.out())
        if k == 4: return "%s + %s" % (self.col(kind="n"), self.out("n"))
        if k == 5: return "substr(%s, 1, 1 + %s %% 3)" % (self.col(kind="t"), self.out("n"))
        if k == 6: return "printf('%%s/%%d', %s, %s)" % (self.col(kind="t"), self.out("n"))
        if k == 7: return "CASE WHEN %s THEN %s ELSE %s END" % (self.cond_outer(), self.col(), self.out())
        return "coalesce(%s, %s)" % (self.col(), self.out())

    def order(self):
        ids = ", ".join(x[1] + ".id" for x in self.a)
        return " ORDER BY %s%s, %s" % (pick([self.col(), self.value(), self.col(kind="n") + " % 3"]), pick(["", " DESC"]), ids)

    def limit(self):
        return pick([" LIMIT 1", " LIMIT 1 OFFSET 1", " LIMIT 1 OFFSET abs(coalesce(%s, 0)) %% 3" % self.out("n")])

    def json(self):
        c = pick(["je.value <> %s" % self.out("n"), "je.value = %s" % self.out("n"), "je.type = 'integer'", "je.value || %s > 'a'" % self.out("t"), "je.key < 2"])
        if R.random() < 0.5:
            return "SELECT %s FROM json_each(o.j) je WHERE %s" % (pick(["count(*)", "max(je.value)", "group_concat(je.value || '/' || %s)" % self.out(), "sum(je.key)"]), c)
        return "SELECT %s FROM p jp, json_each(o.j%s) je WHERE jp.y = je.value AND %s" % (pick(["count(*)", "sum(jp.id)", "min(jp.s || je.value)"]), pick(["", ", '$'"]), c)

    def scalar(self):
        k = R.randrange(10)
        if R.random() < 0.12 and any(x[1] == "o" for x in self.outer): return self.json()
        if k < 3: return "SELECT %s FROM %s%s%s%s" % (self.value(), self.frm, self.where(), self.order(), self.limit())
        if k == 3: return "SELECT count(*) FROM %s%s" % (self.frm, self.where())
        if k == 4: return "SELECT %s(%s) FROM %s%s" % (pick(["max", "min", "sum", "total", "count"]), self.value() if R.random() < .5 else self.col(kind="n"), self.frm, self.where())
        if k == 5:
            v = self.value()
            return "SELECT group_concat(v, '|') FROM (SELECT %s AS v FROM %s%s%s)" % (v, self.frm, self.where(), self.order())
        if k == 6:
            g = pick([self.col(), self.col(kind="n") + " % 4", self.value()])
            h = pick(["", "", " HAVING count(*) > 1", " HAVING count(*) >= coalesce(%s, 1) %% 3" % self.out("n"), " HAVING %s > 1 AND count(*) > 0" % g])
            return "SELECT %s FROM %s%s GROUP BY %s%s ORDER BY %s, %s%s" % (pick(["count(*)", "sum(%s)" % self.col(kind="n"), g]), self.frm, self.where(), g, h, pick(["count(*)", "1"]), g, self.limit())
        if k == 7:
            v = self.value()
            return "SELECT DISTINCT %s FROM %s%s ORDER BY 1%s" % (v, self.frm, self.where(), self.limit())
        if k == 8:
            ids = ", ".join(x[1] + ".id" for x in self.a)
            return "SELECT %s OVER (%sORDER BY %s) FROM %s%s ORDER BY %s%s" % (pick(["row_number()", "sum(%s)" % self.col(kind="n"), "rank()", "lag(%s)" % self.value()]), pick(["", "PARTITION BY %s " % self.col(kind="n")]), pick([ids, self.col() + ", " + ids]), self.frm, self.where(), ids, self.limit())
        return "SELECT %s FROM %s%s UNION SELECT %s FROM q z WHERE z.id = %s ORDER BY 1 LIMIT 1" % (self.col(kind="n"), self.frm, self.where(), pick(["z.y", "z.k"]), self.out("n"))


def sub_pred(outer, depth):
    q = Q(outer, depth)
    k = R.randrange(5)
    if k < 2: return "%sEXISTS (SELECT %s FROM %s%s)" % (pick(["", "NOT "]), pick(["1", "*", q.col()]), q.frm, q.where())
    if k == 2: return "%s %sIN (SELECT %s FROM %s%s)" % (q.out("n"), pick(["", "NOT "]), q.col(kind="n"), q.frm, q.where())
    if k == 3: return "(%s) %s %s" % (q.scalar(), pick(["=", "<", ">=", "IS NOT"]), q.out())
    return "(%s, %s) IN (SELECT %s, %s FROM %s%s)" % (q.out("n"), q.out("n"), q.col(kind="n"), q.col(kind="n"), q.frm, q.where())


def query():
    o = [("o", "o")]
    frm = "o"
    if R.random() < 0.2:
        o.append(("q", "oq"))
        frm = "o JOIN q oq ON oq.y = o.x"
    ids = ", ".join(x[1] + ".id" for x in o)
    sc = lambda: "(%s)" % Q(o, 0).scalar()
    k = R.randrange(7)
    if k < 2: return "SELECT %s, %s FROM %s ORDER BY %s" % (ids, ", ".join(sc() for _ in range(R.randrange(1, 3))), frm, ids)
    if k == 2: return "SELECT %s FROM %s WHERE %s ORDER BY %s" % (ids, frm, sub_pred(o, 0), ids)
    if k == 3: return "SELECT %s FROM %s ORDER BY %s, %s LIMIT %d" % (ids, frm, sc(), ids, R.randrange(1, 40))
    if k == 4: return "SELECT count(*), max(o.id), %s FROM %s GROUP BY %s ORDER BY 1, 2, 3" % (sc().replace("o.id", "o.x") if False else "min(o.x)", frm, sc())
    if k == 5: return "SELECT o.x, sum(%s) FROM %s GROUP BY o.x ORDER BY 1" % (sc(), frm)
    return "SELECT %s, %s FROM %s WHERE %s AND %s ORDER BY %s" % (ids, sc(), frm, sub_pred(o, 0), sub_pred(o, 0), ids)


def change():
    """BEGIN, a change with subqueries, the table, ROLLBACK."""
    t = pick(["o", "p", "p"])
    x = [(t, t)]
    num, txt = {"o": (["k", "x"], "t"), "p": (["k", "y"], "s")}[t]
    where = pick(["", " WHERE %s" % sub_pred(x, 0), " WHERE %s.id %% 3 = 1" % t, " WHERE %s.id < 9" % t])
    k = R.randrange(6)
    if k == 0: q = "DELETE FROM %s WHERE %s" % (t, sub_pred(x, 0))
    elif k == 1: q = "UPDATE %s SET %s = %s%s" % (t, pick(num), sub_pred(x, 0), where)
    elif k == 2: q = "UPDATE %s SET %s = (%s), %s = substr((%s), 1, 40)%s" % (t, pick(num), Q(x, 0).scalar(), txt, Q(x, 0).scalar(), where)
    elif k == 3: q = "UPDATE %s SET %s = coalesce((SELECT z.%s FROM %s z WHERE z.id %s %s.id ORDER BY z.id %s LIMIT 1), 0) + 1%s" % (t, num[1], num[1], t, pick(["<", ">"]), t, pick(["", "DESC"]), where)
    elif k == 4: q = "UPDATE %s SET %s = substr((%s), 1, 40)%s" % (t, txt, Q(x, 0).scalar(), where)
    else: q = "UPDATE %s SET %s = (%s)%s" % (t, pick(num), Q(x, 0).scalar(), where)
    return ["BEGIN", q, "SELECT * FROM %s ORDER BY id" % t, "ROLLBACK"]


def same(x, y):
    if isinstance(x, float) and isinstance(y, (int, float)): return abs(x - y) <= 1e-9 * max(1.0, abs(x))
    if isinstance(x, bytes): return True
    return x == y


st = setup()
db = sqlite3.connect(":memory:", isolation_level=None)
db.setlimit(sqlite3.SQLITE_LIMIT_LENGTH, 5000000)  # (an UPDATE that joins the texts it has just made doubles them with each row)
db.executescript("\n".join(st))
db.execute("PRAGMA automatic_index = OFF")  # (one made for a subquery is not brought up to date while an UPDATE goes on)
qs, want = [], []
while len(qs) < a.n:
    group = change() if R.random() < 0.35 else [query()]
    got, steps = [], [0]
    def step():
        steps[0] += 1
        return steps[0] > 60  # (sqlite3 takes long: not this one)
    db.set_progress_handler(step, 10000)
    try:
        for q in group:
            got.append(db.execute(q).fetchmany(20001))
            if len(got[-1]) > 20000: raise sqlite3.OperationalError("too many rows")  # (gigabytes, now and then)
    except sqlite3.Error as e:
        if "ambiguous" in str(e) or "syntax" in str(e):
            print("not SQL:", e, q)
        db.set_progress_handler(None, 0)
        if db.in_transaction: db.execute("ROLLBACK")
        continue
    if sum(len(str(r)) for g in got for r in g) > 1000000: continue
    qs += group
    want += got
p = subprocess.run([a.bin, "--json"], input="\n".join(st + [q + ";" for q in qs]) + "\n", capture_output=True, text=True)
out = p.stdout.splitlines()[len(st):]
bad = 0
for i, q in enumerate(qs):
    if i >= len(out):
        print("stopped at:", q, "\n", p.stderr[:3000])
        bad += 1
        break
    g = json.loads(out[i])
    if g["ok"] and "rows" not in g: g["rows"] = []
    if g["ok"] and len(g["rows"]) == len(want[i]) and all(all(same(x, y) for x, y in zip(u, v)) for u, v in zip(want[i], g["rows"])):
        continue
    bad += 1
    if bad <= 3:
        print("DIFF", (qs[i - 1] + "; " if q.startswith("SELECT *") else "") + q)
        if not g["ok"]: print("  minidb:", out[i][:300])
        else:
            for u, v in zip(want[i], g["rows"]):
                if not all(same(x, y) for x, y in zip(u, v)):
                    print("  sqlite", str(u)[:200], "\n  minidb", str(v)[:200])
                    break
            else: print("  rows: sqlite", len(want[i]), "minidb", len(g["rows"]))
print("probe_rerun: seed %d, %d queries, %d differ" % (a.seed, len(qs), bad))
sys.exit(1 if bad else 0)
