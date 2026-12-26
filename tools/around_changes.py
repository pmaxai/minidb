#!/usr/bin/env python3
"""Changes around the statements of the public tests: every table of a test
file gets further indexes and triggers when it is made (--plain: none), and
between the file's own statements come changes of its tables, most of them
rolled back again: UPDATE, DELETE, INSERT … SELECT, upserts, RETURNING,
columns and tables renamed, added, dropped; after each the table, what the
triggers wrote and one of the file's queries. SQLite tells the answers
(tools/around.py does the same with queries). Like hidden tests that change
the same tables in other ways.

Only what SQLite 3.45 and this Python's SQLite agree on counts. About one
statement in 100,000 differs because INSERT … SELECT reads its rows in another
order (an OR over several indexes, a LIKE '%…' with a partial index), which
shows in the rowids and in what OR REPLACE leaves.

usage: tools/around_changes.py [--bin ./minidb] [--seed 1] [--rounds 1]
                [--stages 1,2,4,5,8,13] [--file] [--plain] [--tables] [--keep DIR]"""
import argparse
import glob
import json
import os
import random
import re
import sqlite3
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from around import FUNCS, ask, literal, old_answers, other_table, run, same_rows  # noqa: E402
from mutdiff import REPO, mutate, testrun  # noqa: E402
from twist_shell import KEYWORDS  # noqa: E402

# ORDER BY b DESC, b LIMIT 5: the second b decides nothing, but SQLite sorts then instead of walking an index
TWICE = re.compile(r"ORDER BY[^()]*?\b(\w+)( DESC)?,[^()]*\b\1\b[^()]*LIMIT", re.I)
LOG = "CREATE TABLE zz_log (n INTEGER PRIMARY KEY, what TEXT, old, new)"


def name(s):
    return s if re.fullmatch(r"[A-Za-z_]\w*", s) and s.upper() not in KEYWORDS else '"%s"' % s.replace('"', '""')


class Tables:
    """the tables there are now, their columns and some of their values"""
    def __init__(self, db, r):
        self.db, self.r, self.made = db, r, 0

    def all(self):
        out = []
        for (t, sql) in self.db.execute("SELECT name, sql FROM sqlite_schema WHERE type = 'table' AND name NOT LIKE 'sqlite_%' AND name NOT LIKE 'zz_%' ORDER BY name").fetchall():
            if re.match(r"\s*CREATE\s+VIRTUAL", sql, re.I) or re.search(r"_(data|idx|content|docsize|config)$", t):
                continue
            cols = [c[1] for c in self.db.execute("PRAGMA table_xinfo(%s)" % name(t)).fetchall() if c[6] == 0]
            if cols:
                out.append((t, cols, sql))
        return out

    def value(self, t, c):
        r = self.r
        if r.random() < 0.15:
            return r.choice(["NULL", "0", "1", "'a'", "-1", "2.5", "''", "X'41'", "'1'"])
        row = self.db.execute("SELECT %s FROM %s LIMIT 1 OFFSET %d" % (name(c), name(t), r.randint(0, 6))).fetchone()
        v = literal(row[0]) if row else "3"
        return "NULL" if "\0" in v or len(v) > 200 else v

    def cond(self, t, cols, own=""):
        r, c = self.r, self.r.choice(cols)
        x = own + name(c)
        v = lambda: self.value(t, c)
        one = r.choice(["%s = %s" % (x, v()), "%s <> %s" % (x, v()), "%s < %s" % (x, v()), "%s >= %s" % (x, v()), "%s IS %s" % (x, v()), "%s IN (%s, %s, %s)" % (x, v(), v(), v()),
                        "%s BETWEEN %s AND %s" % (x, v(), v()), "%s IS NOT NULL" % x, "%s LIKE '%%a%%'" % x, "%s" % x, "%s = %s" % (x, v()), "%s > %s" % (x, v()),
                        "length(%s) > 2" % x, "%s = (SELECT max(%s) FROM %s)" % (x, name(c), name(t))])
        return one if r.random() < 0.7 else "%s %s %s" % (one, r.choice(["AND", "OR"]), self.cond(t, cols, own))

    def value_of(self, t, cols):
        r, c = self.r, name(self.r.choice(cols))
        return r.choice([c, self.value(t, r.choice(cols)), "%s + 1" % c, "%s || 'x'" % c, "coalesce(%s, 5)" % c, "NULL", r.choice(FUNCS).replace("%s", c).replace("%%", "%")])


def extras(tb, t, cols, sql, r):
    """further indexes and triggers for a table"""
    out = []
    for _ in range(r.choice([0, 1, 1, 2])):
        tb.made += 1
        a, b = name(r.choice(cols)), name(r.choice(cols))
        what = r.choice([a, a, a + " DESC", "%s, %s" % (a, b) if a != b else a, "%s COLLATE NOCASE" % a, "length(%s)" % a, "%s + 1" % a])
        out.append("CREATE INDEX zz_i%d ON %s (%s)%s" % (tb.made, name(t), what, r.choice(["", "", "", " WHERE %s IS NOT NULL" % b, " WHERE %s > 1" % b])))
    for _ in range(r.choice([0, 0, 1, 2])):
        tb.made += 1
        event = r.choice(["INSERT", "UPDATE", "DELETE", "UPDATE OF " + name(r.choice(cols))])
        c = name(r.choice(cols))
        old = "NULL" if event == "INSERT" else "old." + c
        new = "NULL" if event == "DELETE" else "new." + c
        when = r.choice(["", "", " WHEN %s IS NOT NULL" % (old if event == "DELETE" else new), " WHEN %s > 1" % (new if event == "INSERT" else old)])
        body = r.choice(["INSERT INTO zz_log (what, old, new) VALUES ('t%d', %s, %s);" % (tb.made, old, new),
                         "INSERT INTO zz_log (what, old, new) SELECT 't%d', count(*), max(%s) FROM %s;" % (tb.made, c, name(t)), "SELECT 1;",
                         "UPDATE zz_log SET new = %s WHERE old IS %s;" % (new, old)])
        out.append("CREATE TRIGGER zz_g%d %s %s ON %s%s%s BEGIN %s END" % (tb.made, r.choice(["BEFORE", "AFTER", "AFTER"]), event, name(t), r.choice(["", " FOR EACH ROW"]), when, body))
    return out


def change(tb, r):
    """statements that change a table, and look at it"""
    tables = tb.all()
    if not tables:
        return []
    t, cols, sql = r.choice(tables)
    u, ucols, _ = r.choice(tables)
    T, U = name(t), name(u)
    a, b = name(r.choice(cols)), name(r.choice(cols))
    x, y = name(r.choice(ucols)), name(r.choice(ucols))
    back = r.choice(["", "", "", " RETURNING *", " RETURNING %s, %s" % (a, b)])
    others = [z for z in tables if len(z[1]) == len(cols)]
    s = name(r.choice(others)[0])
    names = ", ".join(name(c) for c in cols)
    look = "SELECT %s FROM %s ORDER BY %s" % (names, T, ", ".join(str(i + 1) for i in range(len(cols))))
    k = r.randrange(17)
    if k == 0:
        st = ["DELETE FROM %s WHERE %s%s" % (T, tb.cond(t, cols), back)]
    elif k == 1:
        st = ["DELETE FROM %s WHERE %s %s (SELECT %s FROM %s WHERE %s)%s" % (T, a, r.choice(["IN", "IN", "NOT IN"]), x, U, tb.cond(u, ucols), back)]
    elif k in (2, 3):
        st = ["UPDATE %s SET %s = %s WHERE %s%s" % (T, a, tb.value_of(t, cols), tb.cond(t, cols), back)]
    elif k == 4:
        st = ["UPDATE %s SET %s = %s, %s = %s%s" % (T, a, tb.value_of(t, cols), b, tb.value_of(t, cols), back) if a != b else "UPDATE %s SET %s = %s%s" % (T, a, b, back)]
    elif k == 5:
        st = ["UPDATE %s SET %s = (SELECT %s(z.%s) FROM %s z WHERE z.%s = %s.%s) WHERE %s" % (T, a, r.choice(["max", "min", "count", "sum"]), x, U, y, T, b, tb.cond(t, cols))]
    elif k == 6:
        st = ["UPDATE %s SET %s = z.m FROM (SELECT %s AS k, max(%s) AS m FROM %s GROUP BY %s) AS z WHERE z.k = %s.%s%s" % (T, a, x, y, U, x, T, b, back)]
    elif k == 7:
        st = ["INSERT %sINTO %s (%s) SELECT * FROM (SELECT %s FROM %s WHERE %s)%s" % (r.choice(["", "OR IGNORE ", "OR REPLACE "]), T, names, "*" if s != T else names, s, tb.cond(t, cols) if s == T else "1", back)]
    elif k == 8:
        st = ["%s INTO %s (%s) VALUES (%s)%s" % (r.choice(["INSERT", "REPLACE", "INSERT OR IGNORE"]), T, names, ", ".join(tb.value(t, c) for c in cols), back) for _ in range(3)]
    elif k == 9:
        st = ["INSERT INTO %s (%s) SELECT %s FROM %s WHERE %s ON CONFLICT DO %s%s" % (T, names, names, T, tb.cond(t, cols), r.choice(["NOTHING", "UPDATE SET %s = excluded.%s" % (a, b), "UPDATE SET %s = %s WHERE %s" % (a, tb.value(t, cols[0]), tb.cond(t, cols, T + "."))]), back)]
    elif k == 10:
        st = ["ALTER TABLE %s RENAME COLUMN %s TO zz_c" % (T, a), "SELECT * FROM %s ORDER BY zz_c, %s" % (T, ", ".join(str(i + 1) for i in range(len(cols)))), "UPDATE %s SET zz_c = zz_c WHERE zz_c IS NOT NULL" % T]
        look = "SELECT count(zz_c), max(zz_c) FROM %s" % T
    elif k == 11:
        st = ["ALTER TABLE %s ADD COLUMN zz_n %s" % (T, r.choice(["", "DEFAULT 5", "TEXT DEFAULT 7", "INTEGER NOT NULL DEFAULT 3", "NOT NULL", "TEXT COLLATE NOCASE DEFAULT 'a'", "AS (%s)" % a])),
              "SELECT zz_n, count(*) FROM %s GROUP BY zz_n" % T, "UPDATE %s SET zz_n = %s WHERE %s" % (T, tb.value_of(t, cols), tb.cond(t, cols)), "SELECT zz_n, %s FROM %s ORDER BY 1, 2" % (a, T)]
    elif k == 12:
        st = ["ALTER TABLE %s DROP COLUMN %s" % (T, a), "SELECT * FROM %s ORDER BY 1" % T]
    elif k == 13:
        st = ["ALTER TABLE %s RENAME TO zz_new" % T, "SELECT %s FROM zz_new ORDER BY %s" % (names, ", ".join(str(i + 1) for i in range(len(cols)))), "UPDATE zz_new SET %s = %s WHERE %s = %s" % (a, b, a, tb.value(t, cols[0]))]
    elif k == 14:
        st = ["WITH w AS (SELECT %s AS k FROM %s WHERE %s) DELETE FROM %s WHERE %s IN w%s" % (x, U, tb.cond(u, ucols), T, a, back)]
    elif k == 15:
        st = ["CREATE UNIQUE INDEX zz_u ON %s (%s)" % (T, r.choice([a, "%s, %s" % (a, b) if a != b else a])), "INSERT OR REPLACE INTO %s (%s) SELECT %s FROM %s WHERE %s" % (T, names, names, T, tb.cond(t, cols)),
              "UPDATE OR %s %s SET %s = %s" % (r.choice(["IGNORE", "REPLACE", "ABORT", "FAIL"]), T, a, tb.value(t, cols[0]))]
    else:
        st = ["DROP TABLE %s" % T]
    out = []
    for one in st:
        out += [one] + (["SELECT changes()"] if re.match("UPDATE|DELETE|INSERT|REPLACE|WITH", one) and " FAIL " not in one else [])
    return out + [look, "SELECT %s FROM %s WHERE %s ORDER BY %s" % (a, T, tb.cond(t, cols), a), "SELECT what, old, new, count(*) FROM zz_log GROUP BY 1, 2, 3 ORDER BY 1, 2, 3"]


def script(blocks, args, r, rnd, fts):
    """the statements of a run, and what SQLite says to them"""
    db = sqlite3.connect(":memory:", isolation_level=None, cached_statements=0)
    db.text_factory = lambda b: b.decode("utf-8", "replace")
    steps, stmts, refs, queries = [0], [], [], []

    def budget():
        steps[0] += 1
        return 1 if steps[0] > 5000 else 0
    db.set_progress_handler(budget, 1000)
    tb = Tables(db, r)

    def do(sql):
        if "\0" in sql:
            return False, None, 0, "null character"
        ans = ask(db, sql, steps)
        if "interrupted" in ans[3]:
            return ans
        stmts.append(sql)
        refs.append((ans[0], ans[1], ans[3]))
        return ans
    if not args.plain:
        do(LOG)
    for b in blocks:
        sql = mutate(b.sql, r, 0.1, 0.03).replace("9223372036854775807", "100007" if fts else "9223372036854775807") if rnd else b.sql
        if args.file and re.match(r"\s*(BEGIN|SAVEPOINT|PRAGMA|CREATE\s+TEMP)", sql, re.I):
            break
        if re.search(r"sqlite_(schema|master)|\bEXPLAIN\b", sql, re.I):
            continue
        if args.tables and re.match(r"\s*CREATE", sql, re.I):
            other = other_table(sql, r)
            if ask(db, "SAVEPOINT zz_try", steps)[0]:
                sql = other if ask(db, other, steps)[0] else sql
                ask(db, "ROLLBACK TO zz_try", steps)
                ask(db, "RELEASE zz_try", steps)
        was = db.in_transaction
        before = {t for t, _, _ in tb.all()}
        ok, rows, n, err = do(sql)
        if not (stmts and stmts[-1] is sql):
            break
        if "no such function" in err or "minidb_" in sql or "no such module" in err or re.search(r"\brandom", sql, re.I):
            stmts.pop()
            refs.pop()
            break
        if ok and not args.plain:
            for t, cols, text in tb.all():
                if t not in before:
                    for st in extras(tb, t, cols, text, r):
                        do(st)
        if ok and re.match(r"\s*(SELECT|WITH|VALUES)", sql, re.I) and n and not re.search(r"now|changes\(|current_|last_insert", sql, re.I):
            queries.append(sql)
        if re.match(r"\s*(ROLLBACK|COMMIT|END|RELEASE|BEGIN|SAVEPOINT)", sql, re.I) or was or db.in_transaction or args.file:
            if not args.file:
                continue
        if r.random() < args.often:
            group = change(tb, r)
            keep = r.random() < 0.15 or args.file
            if args.file and any(re.match("ALTER|DROP", st) for st in group):
                continue
            keep or do("SAVEPOINT zz")
            for st in group + queries[-1:]:
                if not args.file or "changes()" not in st:  # (another process may be asked)
                    do(st)
            if not keep:
                do("ROLLBACK TO zz")
                do("RELEASE zz")
                if queries and r.random() < 0.3:
                    do(r.choice(queries[-5:]))
    return stmts, refs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=1)
    ap.add_argument("--often", type=float, default=0.6, help="a change after so many of the file's statements (0 to 1)")
    ap.add_argument("--stages", default="1,2,4,5,8,13")
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--plain", action="store_true", help="no further indexes and triggers")
    ap.add_argument("--tables", action="store_true", help="the tables of the files get other types, collations, constraints, keys")
    ap.add_argument("--keep", metavar="DIR", help="writes a script for each difference there")
    ap.add_argument("--show", type=int, default=30)
    args = ap.parse_args()
    r = random.Random(args.seed)
    files = []
    for s in args.stages.split(","):
        files += sorted(glob.glob(os.path.join(REPO, "tests", "stage" + s, "*.test")))
    total = diff = versions = 0
    for path in files:
        blocks = [b for b in testrun.parse_test_file(path) if b.kind in ("statement", "query")]
        for rnd in range(args.rounds):
            stmts, refs = script(blocks, args, r, rnd, "fts" in path)
            with tempfile.TemporaryDirectory() as tmp:
                try:
                    mine = run(args.bin, stmts, tmp + "/x.db" if args.file else None)
                except (subprocess.TimeoutExpired, json.JSONDecodeError) as e:
                    print("PROBLEM", os.path.basename(path), "round", rnd, e)
                    diff += 1
                    continue
            if len(mine) != len(stmts):
                print("PROBLEM", os.path.basename(path), "round", rnd, "outputs", len(mine), "for", len(stmts))
                diff += 1
                continue
            old = None
            for at, (st, (ok, ref, err), m) in enumerate(zip(stmts, refs, mine)):
                total += 1
                got = m.get("rows")
                if bool(m.get("ok")) != ok:
                    said = (m.get("error") or {}).get("message", "")
                    same = not ok and "unable to use function" in err or \
                        "no such column" in said and ('"' in st or "json_" in st) or "malformed vector" in said or "MATCH" in st and "LIMIT 0" in st or \
                        "cannot store" in said and re.search("IGNORE|NOTHING", st)
                    # (SQLite: "x" is a text then; json_each's own columns in its arguments; no vectors; it does not look at the MATCH; a row whose rowid
                    # is there already is left out before its types are looked at)
                else:
                    same = not ok or (ref == [] if got is None else same_rows(st, ref, got)) or bool(TWICE.search(st)) or bool(re.search(r"\b\w*vec(tor)?\w* *([<>=!]|IS|IN|BETWEEN)", st))
                    # (a vector's column has no affinity here, in SQLite NUMERIC)
                if same:
                    continue
                old = old or old_answers(stmts)
                if old[at] is not None and (isinstance(old[at], str) == ok or (ok and not same_rows(st, ref, old[at]))):
                    versions += 1
                    break  # (the tables may differ from here)
                diff += 1
                if args.keep:
                    with open("%s/changes-%s-%d-%d.sql" % (args.keep, os.path.basename(path), rnd, at), "w") as f:
                        f.write(";\n".join(s.strip().rstrip(";") for s in stmts[:at + 1]) + ";\n")
                if diff <= args.show:
                    print("DIFF", os.path.basename(path), at, "|", re.sub(r"\s+", " ", st)[:600])
                    print("   sqlite", "error: " + err if not ok else json.dumps(ref[:6], ensure_ascii=False)[:300])
                    print("   minidb", json.dumps((got or [])[:6], ensure_ascii=False)[:300] if m.get("ok") else "error: " + (m.get("error") or {}).get("message", ""))
                break
    print("%d statements, %d files where the versions of SQLite part, %d differ" % (total, versions, diff))
    return 1 if diff else 0


if __name__ == "__main__":
    sys.exit(main())
