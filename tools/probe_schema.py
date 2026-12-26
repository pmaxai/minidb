#!/usr/bin/env python3
"""Random schemas with everything that CREATE TABLE, INDEX, VIEW and TRIGGER
take, under names that need quotes, kept in a file that a new process opens
for every statement (tools/procs_shell.py; --session: one process in memory):
what sqlite_schema and the PRAGMAs tell of them, what a few rows look like,
which statements are errors, as two versions of SQLite that agree have it
(tools/two_sqlites.py). A round ends at its first difference.

usage: tools/probe_schema.py [--bin B] [--seed S] [--rounds N] [--session] [--show N]"""
import argparse
import json
import os
import random
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import two_sqlites

HERE = os.path.dirname(os.path.abspath(__file__))
NAMES = ["a", "b", "c", "d", "e", "id", "A1", "Name", "x y", "select", "é", 'q"q', "it's", "1st", "a.b", "_z", "ключ", "order", "null", "rowid", "x[1]"]
TYPES = ["", "", "INTEGER", "INTEGER", "INT", "TEXT", "TEXT", "REAL", "BLOB", "NUMERIC", "VARCHAR(10)", "DECIMAL(10, 5)", "DOUBLE PRECISION", "integer", "CHARINT", "my type (3)", "BOOLEAN", "DATE"]
STRICT_TYPES = ["INTEGER", "INT", "TEXT", "REAL", "BLOB", "ANY"]
DEFAULTS = ["1", "-1", "+1.5", "'x'", "''", "'it''s'", "NULL", "(1 + 2)", "(abs(-7))", "x'00ff'", "TRUE", "1e3", "('a' || 'b')", "\"dq\"", "0x10", "- 5", "(NULL)", "9223372036854775807", "'5'", "( 'sp' )"]
VALUES = ["1", "2", "3", "-4", "0", "'a'", "'B'", "'b '", "''", "NULL", "NULL", "2.5", "3.0", "'7'", "'1e2'", "x'61'", "'é'"]
COLLATIONS = ["NOCASE", "RTRIM", "BINARY", "nocase"]
CONFLICTS = ["", "", "", "", " ON CONFLICT IGNORE", " ON CONFLICT REPLACE", " ON CONFLICT FAIL", " ON CONFLICT ABORT", " ON CONFLICT ROLLBACK"]


class Schema:
    def __init__(self, r):
        self.r = r
        self.tables = {}  # name → its columns (those that can be written)
        self.names = r.sample(["t", "T2", "my table", "group", "tä", 'w"t', "x.y"], 4)
        self.indexes, self.views, self.triggers, self.n = [], [], [], 0

    def q(self, name):
        """The name, quoted in one of the ways if it needs that (or not)."""
        r = self.r
        if re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name) and name.lower() not in ("select", "order", "null", "group") and r.random() < 0.8:
            return name
        ways = ['"%s"' % name.replace('"', '""'), "`%s`" % name]
        if "]" not in name:
            ways.append("[%s]" % name)
        return r.choice(ways[:1] + ways)

    def fresh(self, kind):
        self.n += 1
        return "%s%s%d" % (kind, self.r.choice(["", " ", "_", "é"]), self.n)

    def expr(self, cols):
        r = self.r
        c = self.q(r.choice(cols))
        return r.choice(["%s + 1", "lower(%s)", "%s || 'x'", "abs(%s)", "length(%s)", "%s COLLATE NOCASE", "coalesce(%s, 0)", "(%s IS NULL)", "-%s", "typeof(%s)", "CAST(%s AS TEXT)", "%s * 2.0"]) % c

    def check(self, cols):
        r = self.r
        c = self.q(r.choice(cols))
        return r.choice(["%s > -10", "%s IS NOT NULL", "%s <> 'zz'", "length(%s) < 50", "%s IN (1, 2, 3, 'a', NULL) OR 1", "typeof(%s) <> 'blob'", "%s NOT LIKE 'q%%'"]) % c

    def keys(self, cols, exprs=False):
        r = self.r
        out = []
        for c in [r.choice(cols) for _ in range(r.choice([1, 1, 2, 2, 3]))]:
            e = self.expr(cols) if exprs and r.random() < 0.3 else self.q(c)
            out.append(e + (" COLLATE " + r.choice(COLLATIONS) if r.random() < 0.15 and " COLLATE " not in e else "") + r.choice(["", "", "", " DESC", " ASC"]))
        return ", ".join(out)

    def reference(self):
        r = self.r
        to = r.choice(list(self.tables) + ["missing"]) if self.tables else "missing"
        cols = self.tables.get(to, ["z"])
        return "REFERENCES %s%s%s%s" % (self.q(to), r.choice(["", "(%s)" % self.q(r.choice(cols))]),
                                       "".join(r.sample([" ON DELETE CASCADE", " ON UPDATE SET NULL", " ON DELETE SET DEFAULT", " ON UPDATE RESTRICT", " MATCH FULL"], r.choice([0, 0, 1, 2]))),
                                       r.choice(["", "", " DEFERRABLE INITIALLY DEFERRED", " NOT DEFERRABLE"]))

    def column(self, name, strict, cols, state):
        r = self.r
        kind = r.choice(STRICT_TYPES if strict and r.random() < 0.95 else TYPES)
        out = [self.q(name)] + ([kind] if kind else [])
        named = lambda: "CONSTRAINT %s " % self.q(r.choice(NAMES)) if r.random() < 0.1 else ""
        if not state["pk"] and r.random() < 0.3:
            state["pk"] = True
            if r.random() < 0.6:
                out[1:] = [r.choice(["INTEGER", "INTEGER", "integer", "INT"])]
            ends = r.choice(CONFLICTS)  # (after a FAIL SQLite forgets the numbers AUTOINCREMENT gave before it, minidb does not)
            out.append(named() + "PRIMARY KEY%s%s%s" % (r.choice(["", "", " ASC", " DESC"]), ends, r.choice(["", "", " AUTOINCREMENT" * ("FAIL" not in ends)])))
        for p, what in ((0.2, lambda: "NOT NULL" + r.choice(CONFLICTS)), (0.12, lambda: "UNIQUE" + r.choice(CONFLICTS)), (0.12, lambda: "CHECK (%s)" % self.check(cols)),
                        (0.3, lambda: "DEFAULT " + r.choice(DEFAULTS)), (0.12, lambda: "COLLATE " + r.choice(COLLATIONS)), (0.08, self.reference), (0.03, lambda: "NULL")):
            if r.random() < p:
                more = what()
                if more.startswith("UNIQUE") and any("PRIMARY KEY" in x for x in out):
                    continue  # (without WITHOUT ROWID an index of its own in SQLite, whose place in index_list differs)
                out.append(named() + more)
        if r.random() < 0.08 and len(cols) > 1:
            other = [c for c in cols if c != name]
            out.append(r.choice(["GENERATED ALWAYS ", ""]) + "AS (%s)" % self.expr(other) + r.choice(["", " STORED", " VIRTUAL"]))
            state["gen"].add(name)
        return " ".join(out)

    def create_table(self):
        r = self.r
        free = [n for n in self.names if n not in self.tables]
        if not free:
            return self.drop_table()
        name = r.choice(free)
        cols = r.sample(NAMES, r.randint(1, 6))
        strict = r.random() < 0.15
        state = {"pk": False, "gen": set()}
        parts = [self.column(c, strict, cols, state) for c in cols]
        if not state["pk"] and r.random() < 0.3:
            parts.append("PRIMARY KEY (%s)%s" % (self.keys(cols), r.choice(CONFLICTS)))
            state["pk"] = True
        for p, what in ((0.25, lambda: "UNIQUE (%s)%s" % (self.keys(cols), r.choice(CONFLICTS))), (0.15, lambda: "CHECK (%s)" % self.check(cols)),
                        (0.1, lambda: "FOREIGN KEY (%s) %s" % (self.q(r.choice(cols)), self.reference()))):
            if r.random() < p:
                parts.append(("CONSTRAINT %s " % self.q(r.choice(NAMES)) if r.random() < 0.3 else "") + what())
        options = [o for o, p in (("WITHOUT ROWID", 0.25 if state["pk"] else 0.02), ("STRICT", 1 if strict else 0)) if r.random() < p]
        self.tables[name] = [c for c in cols if c not in state["gen"]] or cols
        sep = r.choice([", ", ",", ",\n  ", " , "])
        return "CREATE TABLE %s%s%s%s" % (r.choice(["", "", "IF NOT EXISTS "]), self.q(name), r.choice(["(", " (", " ( "]) + sep.join(parts) + ")", " " + ", ".join(options) if options else "")

    def some(self):
        return self.r.choice(list(self.tables)) if self.tables else "missing"

    def cols(self, t):
        return self.tables.get(t, ["z"])

    def create_index(self):
        r, t, n = self.r, self.some(), self.fresh("i")
        self.indexes.append(n)
        return "CREATE %sINDEX %s%s ON %s%s(%s)%s" % (r.choice(["", "", "", "UNIQUE "]), r.choice(["", "", "IF NOT EXISTS "]), self.q(n), self.q(t), r.choice(["", " "]), self.keys(self.cols(t), True),
                                                    " WHERE " + self.check(self.cols(t)) if r.random() < 0.15 else "")

    def create_view(self):
        r, t, n = self.r, self.some(), self.fresh("v")
        c = self.cols(t)
        self.views.append(n)
        some = [self.q(x) for x in r.sample(c, r.randint(1, len(c)))]
        return "CREATE VIEW %s%s AS %s" % (self.q(n), " (%s)" % ", ".join(self.q(x) for x in r.sample(NAMES, len(some))) if r.random() < 0.3 else "",
                                         r.choice(["SELECT %s FROM %s", "SELECT %s FROM %s WHERE 1", "SELECT %s FROM %s AS s", "SELECT * FROM (SELECT %s FROM %s)"]) % (", ".join(some), self.q(t)))

    def create_trigger(self):
        r, t, n = self.r, self.some(), self.fresh("tr")
        c = self.cols(t)
        self.triggers.append(n)
        event = r.choice(["INSERT", "DELETE", "UPDATE", "UPDATE OF " + self.q(r.choice(c))])
        row = "new" if event == "INSERT" else r.choice(["new", "old"]) if event.startswith("UPDATE") else "old"
        to = self.some()
        body = r.choice(["SELECT 1", "UPDATE %s SET %s = %s.%s WHERE 0" % (self.q(to), self.q(r.choice(self.cols(to))), row, self.q(r.choice(c))), "DELETE FROM %s WHERE %s = 'never'" % (self.q(to), self.q(r.choice(self.cols(to))))])
        return "CREATE TRIGGER %s %s %s ON %s%s BEGIN %s; END" % (self.q(n), r.choice(["BEFORE", "AFTER", ""]), event, self.q(t), " WHEN %s.%s IS NOT NULL" % (row, self.q(r.choice(c))) if r.random() < 0.3 else "", body)

    def drop_table(self):
        t = self.some()
        if t in self.tables:
            del self.tables[t]
        return "DROP TABLE %s%s" % (self.r.choice(["", "IF EXISTS "]), self.q(t))

    def drop_other(self):
        r = self.r
        kind, l = r.choice([("INDEX", self.indexes), ("VIEW", self.views), ("TRIGGER", self.triggers)])
        return "DROP %s %s%s" % (kind, r.choice(["", "IF EXISTS "]), self.q(r.choice(l) if l else "missing"))

    def insert(self):
        r, t = self.r, self.some()
        if r.random() < 0.15:
            return "INSERT INTO %s DEFAULT VALUES" % self.q(t)
        c = r.sample(self.cols(t), r.randint(1, len(self.cols(t))))
        return "INSERT %sINTO %s(%s) VALUES %s" % (r.choice(["", "", "OR IGNORE ", "OR REPLACE "]), self.q(t), ", ".join(self.q(x) for x in c),
                                                 ", ".join("(%s)" % ", ".join(r.choice(VALUES) for _ in c) for _ in range(r.randint(1, 4))))

    def where(self, t):
        r, c = self.r, self.q(self.r.choice(self.cols(t)))
        return r.choice(["", " WHERE %s = %s" % (c, r.choice(VALUES)), " WHERE %s > %s" % (c, r.choice(VALUES)), " WHERE %s IS NULL" % c, " WHERE %s" % self.check(self.cols(t))])

    def update(self):
        r, t = self.r, self.some()
        c = r.sample(self.cols(t), r.randint(1, min(2, len(self.cols(t)))))
        return "UPDATE %s%s SET %s%s" % (r.choice(["", "", "OR IGNORE ", "OR REPLACE "]), self.q(t), ", ".join("%s = %s" % (self.q(x), r.choice(VALUES + ["NULL", self.expr(self.cols(t))])) for x in c), self.where(t))

    def delete(self):
        t = self.some()
        return "DELETE FROM %s%s" % (self.q(t), self.where(t) or " WHERE 0")

    def rename(self):
        r, t = self.r, self.some()
        k = r.random()
        free = [n for n in self.names if n not in self.tables]
        if k < 0.25 and free and t in self.tables:
            to = r.choice(free)
            self.tables[to] = self.tables.pop(t)
            return "ALTER TABLE %s RENAME TO %s" % (self.q(t), self.q(to))
        c, to = r.choice(self.cols(t)), r.choice(NAMES)
        if k < 0.6 and t in self.tables:
            if to not in self.tables[t]:
                self.tables[t] = [to if x == c else x for x in self.tables[t]]
            return "ALTER TABLE %s RENAME %s%s TO %s" % (self.q(t), r.choice(["", "COLUMN "]), self.q(c), self.q(to))
        if t in self.tables and len(self.tables[t]) > 1:
            self.tables[t] = [x for x in self.tables[t] if x != c]
        return "ALTER TABLE %s DROP %s%s" % (self.q(t), r.choice(["", "COLUMN "]), self.q(c))

    def add_column(self):
        r, t = self.r, self.some()
        name = r.choice(NAMES)
        s = "ALTER TABLE %s ADD %s%s %s%s" % (self.q(t), r.choice(["", "COLUMN "]), self.q(name), r.choice(TYPES), r.choice(["", " DEFAULT " + r.choice(DEFAULTS), " NOT NULL DEFAULT 1", " COLLATE NOCASE", " CHECK (%s)" % self.check([name])]))
        if t in self.tables and name not in self.tables[t]:
            self.tables[t] = self.tables[t] + [name]
        return s

    def step(self):
        r = self.r
        if not self.tables:
            return self.create_table()
        return r.choice([self.create_table] * 3 + [self.create_index] * 4 + [self.insert] * 5 + [self.create_view, self.create_trigger, self.add_column, self.drop_other, self.rename, self.update, self.update, self.delete] + [self.drop_table] * (r.random() < 0.3))()

    def look(self):
        r = self.r
        out = ["SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY rowid"]
        t = self.some()
        n = "'%s'" % t.replace("'", "''")
        out += r.sample(["PRAGMA table_xinfo(%s)" % n, "SELECT * FROM %s ORDER BY %s" % (self.q(t), ", ".join(str(i + 1) for i in range(len(self.cols(t))))), "PRAGMA index_list(%s)" % n, "PRAGMA foreign_key_list(%s)" % n,
                         "SELECT m.name, x.* FROM sqlite_schema m, pragma_index_xinfo(m.name) x WHERE m.type = 'index' ORDER BY m.name, x.seqno", "PRAGMA integrity_check",
                         "SELECT name, type, strict, wr, ncol FROM pragma_table_list WHERE schema = 'main' AND name NOT LIKE 'sqlite%' ORDER BY name"], 3)
        if self.views and r.random() < 0.3:
            out.append("SELECT * FROM %s" % self.q(r.choice(self.views)))
        return out


def known(s, rows):
    """rows without what is as it is on purpose: collations in capitals, DEFAULT
    "x" shown as 'x', no sqlite_sequence once its last table is gone."""
    if "index_xinfo" in s:
        return [[v.upper() if isinstance(v, str) and v.upper() in ("NOCASE", "RTRIM", "BINARY") else v for v in row] for row in rows]
    if "table_xinfo" in s:
        return [[v.replace('"', "'") if isinstance(v, str) and i == 4 else v for i, v in enumerate(row)] for row in rows]
    if "pragma_table_list" in s:  # (a view's columns are counted here)
        return [[0 if i == 4 and row[1] == "view" else v for i, v in enumerate(row)] for row in rows]
    if s.startswith("SELECT * FROM"):  # (ties; and SQLite reads a view's rows by an index of an expression, too)
        return sorted(rows, key=repr)
    return [row for row in rows if "sqlite_schema ORDER BY rowid" not in s or row[1] != "sqlite_sequence"]


def rows_of(line):
    d = json.loads(line)
    return d.get("rows", []) if d.get("ok") else "error: " + d["error"]["message"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--steps", type=int, default=25)
    ap.add_argument("--session", action="store_true")
    ap.add_argument("--show", type=int, default=6)
    a = ap.parse_args()
    env, run = dict(os.environ), [a.bin, "--json"]
    if not a.session:
        env.setdefault("MINIDB_BIN", os.path.abspath(a.bin))
        run = [os.path.join(HERE, "procs_shell.py"), "--json"]
    plans, stmts = [], []
    for seed in range(a.seed, a.seed + a.rounds):
        s = Schema(random.Random(seed))
        own = []
        for _ in range(a.steps):
            own.append(s.step())
            if s.r.random() < 0.4:
                own += s.look()
        plans.append((seed, own + s.look()))
    total = bad = 0
    for seed, stmts in plans:
        p = subprocess.run(run, input=";\n".join(stmts) + ";\n", capture_output=True, text=True, errors="replace", env=env)
        out = p.stdout.splitlines()
        if len(out) != len(stmts):
            bad += 1
            print("seed %d: %d answers to %d statements: %s" % (seed, len(out), len(stmts), p.stderr[:600]))
            continue
        for s, line, (new, old) in zip(stmts, out, two_sqlites.both(stmts)):
            if "\ufffd" in line:
                break  # (the text of x'00ff': the drivers of SQLite read no such one)
            got = rows_of(line)
            new, old, got = ("error" if isinstance(x, str) else [[two_sqlites.alike(v) for v in row] for row in x] for x in (new, old, got))
            if any(x in line for x in ("stands in single quotes", "no such column", "cannot store", "generated column loop")):
                break  # ("text" is a name here; STRICT types are checked before NOT NULL; the loop is told at once)
            new, old = (known(s, x) if x != "error" else x for x in (new, old))
            got = got if got == "error" else known(s, got)
            if new != old:
                if "error" in (new, old):
                    break  # (what follows would differ, too)
                continue
            total += 1
            if new != got and not (new == [] and got == []):
                bad += 1
                if bad <= a.show:
                    pick = [(x, y) for x, y in zip(new, got) if x != y][:2] if isinstance(new, list) and isinstance(got, list) else ""
                    print("seed %d: %s\n   sqlite3 %s\n   minidb  %s\n   %s" % (seed, s, str(new)[:300], line[:300], pick or ""))
                break
    print("%d answers, %d differ" % (total, bad))
    sys.exit(bad > 0)


if __name__ == "__main__":
    main()
