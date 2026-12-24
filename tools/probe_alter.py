#!/usr/bin/env python3
"""Tables that change while they hold rows, against sqlite3: random CREATE
TABLE (defaults, NOT NULL, CHECK, UNIQUE, generated columns, COLLATE, STRICT),
ALTER TABLE (ADD, DROP, RENAME COLUMN, RENAME TO), indexes (also on
expressions and partial), views over the table and triggers on it (that name
its columns and those of another table, ALTERed too), among INSERTs, UPDATEs and
DELETEs, transactions rolled back; constraints with names, REFERENCES,
comments and odd spacing, ADD CHECK, DROP CONSTRAINT, SET and DROP NOT NULL.
After every statement: the rows, PRAGMA table_xinfo and index_list, the
views' rows, all of sqlite_schema with the CREATE texts, the triggers' texts
and the table they write to.

  tools/probe_alter.py [--bin ./minidb] [--seed N] [--rounds N] [--steps N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NAMES = ["a", "b", "c", "d", "e", "f", "g h", "Order", "x1"]


def q(n):
    return f'"{n}"' if " " in n or n.lower() == "order" else n


def spaced(r, sql):
    """sql with comments, line ends and more spaces at some of its spaces."""
    if r.random() < 0.6:
        return sql
    out, quote = "", None
    for c in sql:
        if quote:
            quote = None if c == quote else quote
        elif c in "'\"":
            quote = c
        elif c == " " and r.random() < 0.15:
            c = r.choice(["  ", "\n  ", " /* a, b */ ", " -- c)\n", "\t", "/**/"])
        out += c
    return out


class Model:
    """What the table may look like now (only to write likely statements)."""

    def __init__(self, r):
        self.r, self.t, self.cols, self.ix, self.views, self.n, self.cons = r, "t", [], [], [], 0, 0
        self.log, self.lcols, self.trs = "log", ["m", "n", "o"], []

    def name(self):
        return self.r.choice(NAMES + self.cols if self.r.random() < 0.15 else [n for n in NAMES if n not in self.cols] or NAMES)

    def col(self):
        return q(self.r.choice(self.cols)) if self.cols and self.r.random() < 0.95 else self.r.choice(["nope", "rowid"])

    def renamed(self):
        n = self.name()
        return f'"{n}"' if self.r.random() < 0.15 else q(n)

    def lit(self):
        return self.r.choice(["NULL", "1", "2", "-7", "3.5", "0", "'x'", "'abc'", "'12'", "x'0102'", "1e3", "'A'", "' b '"])

    def expr(self, named=False):
        """named: columns may be called by their table, too (CHECKs, partial indexes)."""
        r = self.r
        c = (self.t + "." if named and r.random() < 0.3 else "") + self.col()
        return r.choice([f"{c} + 1", f"{c} || 'x'", f"upper({c})", f"coalesce({c}, {self.lit()})", f"length({c}) * 2", f"{c} > {self.lit()}", f"CASE WHEN {c} THEN 1 ELSE {self.col()} END",
                         f"{c} || '-' || {self.col()}", f"abs({c})", f"{c} IS NULL", f"substr({c}, 1, 2)", "7", f"{c} IN (1, 2, 'x')", f"{c} COLLATE NOCASE = 'X'"])

    def coldef(self, alter=False):
        r = self.r
        n = self.name()
        s = q(n) + r.choice(["", " INT", " INTEGER", " TEXT", " REAL", " BLOB", " NUMERIC", " VARCHAR(10)", " INT", " TEXT"])
        k = r.random()
        if k < 0.25:
            s += " " + r.choice(["AS", "GENERATED ALWAYS AS"]) + f" ({self.expr()})" + r.choice(["", " STORED", " VIRTUAL"])
        else:
            for x in r.sample([f" DEFAULT {self.lit()}", " DEFAULT (1 + 2)", " NOT NULL", " UNIQUE", f" CHECK ({self.expr(True)})", " COLLATE NOCASE", " DEFAULT 'it''s'", " DEFAULT -5"],
                              r.choice([0, 0, 1, 1, 2])):
                s += self.named() + x
            if r.random() < 0.07:
                s += self.named() + self.references()
        return n, s

    def named(self):
        if self.r.random() < 0.8:
            return ""
        self.cons += 1
        name = self.r.choice(["k", "K", "c"]) + str(self.cons % 5)
        return " CONSTRAINT " + (f'"{name}"' if self.r.random() < 0.2 else name)

    def references(self):
        return f" REFERENCES {self.r.choice([self.t, self.log, 'gone'])}" + self.r.choice(["", f"({self.col()})", " ON DELETE CASCADE", " MATCH FULL NOT DEFERRABLE", " ON UPDATE SET NULL DEFERRABLE INITIALLY DEFERRED"])

    def constraint(self):
        """The forms of ALTER TABLE for constraints."""
        r, t = self.r, self.t
        name = r.choice(["k", "K", "c"]) + str(r.randint(0, 4))
        return r.choice([f"ALTER TABLE {t} ADD CHECK ({self.expr(True)} IS NOT 77)", f"ALTER TABLE {t} ADD CONSTRAINT {name} CHECK ({self.expr(True)}){r.choice(['', ' ON CONFLICT FAIL'])}",
                         f"ALTER TABLE {t} DROP CONSTRAINT {name}", f"ALTER TABLE {t} DROP CONSTRAINT {name}", f"ALTER TABLE {t} DROP CONSTRAINT {name}",
                         f"ALTER TABLE {t} ALTER {r.choice(['', 'COLUMN '])}{self.col()} SET NOT NULL{r.choice(['', ' ON CONFLICT REPLACE'])}", f"ALTER TABLE {t} ALTER {self.col()} DROP NOT NULL"])

    def ctas(self):
        self.n += 1
        names = self.r.sample(NAMES + ["key", "select", "1x", "abort", "a.b", "Ünï"], self.r.randint(1, 6))
        return f"CREATE TABLE ct{self.n} AS SELECT " + ", ".join(self.r.choice(["1", "'x'", "2.5", "NULL", "x'01'", "CAST(1 AS NUMERIC)", "-1"]) + f' AS "{n}"' for n in names)

    def create(self):
        r = self.r
        self.cols, defs = [], []
        if r.random() < 0.5:
            defs.append("id INTEGER PRIMARY KEY")
            self.cols.append("id")
        for _ in range(r.randint(2, 4)):
            n, s = self.coldef()
            defs.append(s)
            self.cols.append(n)
        for _ in range(r.choice([0, 0, 0, 1, 2])):
            defs.append(self.named().strip() + " " + r.choice([f"FOREIGN KEY ({self.col()}){self.references()}",f"UNIQUE ({self.col()}, {self.col()})", f"CHECK ({self.expr(True)})", f"PRIMARY KEY ({self.col()})"]))
        return f"CREATE TABLE t{r.choice(['', ' '])}({r.choice([', ', ', ', ','])
                                                     .join(defs)}{r.choice(['', '', ' '])})"

    def trigger(self):
        """CREATE TRIGGER on the table; its statements read NEW, OLD, the table and log."""
        r, t, log = self.r, self.t, self.log
        self.n += 1
        ev = r.choice(["INSERT", "DELETE", "UPDATE", f"UPDATE OF {q(r.choice(self.cols or ['a']))}, {q(r.choice(self.cols or ['a']))}"])
        row = "old" if ev == "DELETE" else "new" if ev == "INSERT" else r.choice(["new", "old", "NEW"])
        m, n = r.choice(self.lcols), r.choice(self.lcols)
        body = []
        for _ in range(r.randint(1, 3)):
            body.append(r.choice([
                f"INSERT INTO {log}({m}) VALUES ({row}.{self.col()});",
                f"INSERT INTO {log}({m}, {n}) SELECT {self.col()}, {row}.{self.col()} FROM {t} WHERE {self.expr()} LIMIT 2;" if m != n else f"INSERT INTO {log} VALUES (1, {row}.{self.col()}, 3);",
                f"UPDATE {log} SET {m} = {row}.{self.col()} WHERE {n} IS NULL;",
                f"UPDATE {log} AS k SET {m} = k.{n} WHERE k.{n} > {row}.{self.col()};",
                f"DELETE FROM {log} WHERE {m} = {row}.{self.col()} AND {n} IN (SELECT {self.col()} FROM {t});",
                f"DELETE FROM {log} AS k WHERE k.{m} IN (SELECT x.{self.col()} FROM {t} AS x WHERE x.{self.col()} = k.{n});",
                f"SELECT count(*) FROM {t}, {log} WHERE {t}.{self.col()} = {log}.{m};",
                f"INSERT INTO {log}({m}) SELECT max({t}.{self.col()}) FROM {t} GROUP BY {self.col()};"]))
        when = r.choice(["", "", f" WHEN {row}.{self.col()} > 1", f" WHEN {row}.{self.col()} IS NOT (SELECT max({m}) FROM {log})"])
        name = f"g{self.n}"
        self.trs.append(name)
        return f"CREATE TRIGGER {name} {r.choice(['AFTER', 'AFTER', 'BEFORE'])} {ev} ON {t}{when} BEGIN {' '.join(body)} END"

    def change_log(self):
        r, log = self.r, self.log
        self.n += 1
        return r.choice([f"ALTER TABLE {log} RENAME COLUMN {r.choice(self.lcols)} TO {r.choice(['m', 'n', 'o', 'p', 'k'])}{self.n % 3}", f"ALTER TABLE {log} RENAME TO log{self.n}",
                         f"ALTER TABLE {log} DROP COLUMN {r.choice(self.lcols)}", f"ALTER TABLE {log} ADD COLUMN w{self.n}"])

    def step(self):
        r, t = self.r, self.t
        if self.with_triggers and r.random() < 0.22:
            k = r.random()
            return self.trigger() if k < 0.45 else self.change_log() if k < 0.9 or not self.trs else f"DROP TRIGGER {r.choice(self.trs)}"
        k = r.random()
        if r.random() < 0.12:
            return self.constraint()
        if r.random() < 0.01:
            return self.ctas()
        if k < 0.3:
            cs = r.sample(self.cols, r.randint(1, len(self.cols))) if self.cols else ["a"]
            return f"INSERT {r.choice(['', '', 'OR IGNORE ', 'OR REPLACE '])}INTO {t} ({', '.join(map(q, cs))}) VALUES " + ", ".join(
                "(" + ", ".join(self.lit() for _ in cs) + ")" for _ in range(r.randint(1, 3)))
        if k < 0.38:
            return f"UPDATE {t} SET {self.col()} = {r.choice([self.lit(), self.expr()])}" + r.choice(["", f" WHERE {self.expr()}"])
        if k < 0.42:
            return f"DELETE FROM {t} WHERE {self.expr()}"
        if k < 0.6:
            n, s = self.coldef(True)
            return f"ALTER TABLE {t} ADD {r.choice(['', 'COLUMN '])}{s}"
        if k < 0.7:
            return f"ALTER TABLE {t} DROP COLUMN {self.col()}"
        if k < 0.8:
            return f"ALTER TABLE {t} RENAME {r.choice(['', 'COLUMN '])}{self.col()} TO {self.renamed()}"
        if k < 0.83:
            self.n += 1
            return f"ALTER TABLE {t} RENAME TO t{self.n}"
        if k < 0.9:
            self.n += 1
            return f"CREATE {r.choice(['', '', 'UNIQUE '])}INDEX i{self.n} ON {t} ({r.choice([self.col(), self.col(), self.col() + ' DESC, ' + self.col(), self.expr()])})" + r.choice(
                ["", "", f" WHERE {self.expr(True)}"])
        if k < 0.92:
            return f"DROP INDEX i{r.randint(1, self.n + 1)}"
        if k < 0.95:
            self.n += 1
            v = f"v{self.n}"
            self.views.append(v)
            return f"CREATE VIEW {v} AS SELECT {r.choice(['*', self.col(), self.expr() + ' AS z'])} FROM {t}" + r.choice(["", f" WHERE {self.expr()}"])
        if k < 0.96 and self.views:
            return f"DROP VIEW {r.choice(self.views)}"
        return r.choice(["BEGIN", "COMMIT", "ROLLBACK", "SELECT 1"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--steps", type=int, default=30)
    ap.add_argument("--triggers", type=float, default=0.5, help="share of the rounds with triggers")
    ap.add_argument("--temp", type=float, default=0, help="share of the triggers and views that are TEMP")
    ap.add_argument("--messages", action="store_true", help="also compare the errors' texts")
    ap.add_argument("--dump", action="store_true", help="print the statements of a round that differs")
    a = ap.parse_args()
    bad = total = fails = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        db = sqlite3.connect(":memory:", isolation_level=None)
        sts, want = [], []

        def add(st):
            if a.temp and st.startswith(("CREATE TRIGGER", "CREATE VIEW")) and r.random() < a.temp:
                st = "CREATE TEMP" + st[6:]
            sts.append(st)
            try:
                want.append([[z.hex() if isinstance(z, bytes) else z for z in row] for row in db.execute(st).fetchall()])
                return True
            except sqlite3.Error as e:
                want.append(str(e))
                return False
        m = Model(r)
        while not add(spaced(r, m.create())):
            pass
        m.with_triggers = r.random() < a.triggers
        if m.with_triggers:
            add("CREATE TABLE log(m, n, o)")
        for _ in range(a.steps):
            st = m.step()
            add(spaced(r, st) if st.startswith(("CREATE", "ALTER")) and "TRIGGER" not in st and "VIEW" not in st else st)
            try:
                m.t = db.execute("SELECT name FROM sqlite_schema WHERE type = 'table' AND name LIKE 't%'").fetchone()[0]
                m.cols = [x[1] for x in db.execute(f"PRAGMA table_xinfo({m.t})")]
                if m.with_triggers:
                    m.log = db.execute("SELECT name FROM sqlite_schema WHERE type = 'table' AND name LIKE 'log%'").fetchone()[0]
                    m.lcols = [x[1] for x in db.execute(f"PRAGMA table_info({m.log})")]
            except (sqlite3.Error, TypeError):
                pass
            if m.with_triggers:
                add("SELECT name, tbl_name, sql FROM sqlite_schema WHERE type = 'trigger' ORDER BY name")
                add(f"SELECT * FROM {m.log}")
            add(f"SELECT * FROM {m.t}")
            add(f"PRAGMA table_xinfo({m.t})")
            add(f"PRAGMA index_list({m.t})")
            add("SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY name")
            if a.temp:
                add("SELECT type, name, tbl_name, sql FROM sqlite_temp_schema ORDER BY name")
            for v in m.views[-2:]:
                add(f"SELECT * FROM {v}")
        p = subprocess.run([a.bin, "--json"], input=";\n".join(sts) + ";\n", capture_output=True, text=True, errors="replace")
        out = p.stdout.strip().split("\n")
        if p.returncode or len(out) != len(sts):
            print(f"seed {seed}: exit {p.returncode}, {len(out)} answers for {len(sts)}: {sts[len(out)] if len(out) < len(sts) else ''}\n{p.stderr[:1500]}")
            bad += 1
            continue

        def plain(v):
            return v["blob"] if isinstance(v, dict) and "blob" in v else v
        for i, (st, w, got) in enumerate(zip(sts, want, out)):
            total += 1
            g = json.loads(got)
            fails += isinstance(w, str)
            if isinstance(w, str):
                same = not g["ok"] and (not a.messages or g["error"]["message"] == w)
                if g["ok"] and g.get("changes") == 0 and st.startswith(("INSERT", "UPDATE", "DELETE")):
                    same = "constraint" not in w  # (a trigger that names what is gone counts here when it runs)
            else:
                gr = [[plain(v) for v in row] for row in g.get("rows", w)]
                same = g["ok"] and (gr == w or (" FROM v" in st and sorted(map(repr, gr)) == sorted(map(repr, w))))  # (SQLite may walk an index)
            if not same:
                bad += 1
                if a.dump:
                    print(";\n".join(s for s in sts[:i + 1] if not s.startswith(("SELECT", "PRAGMA"))) + f";\n{st};")
                before = [s for s in sts[:i + 1] if not s.startswith(("SELECT", "PRAGMA"))]
                if isinstance(w, list) and g.get("rows") is not None:
                    gr = [[plain(v) for v in row] for row in g["rows"]]
                    w, got = [z for z in w if z not in gr][:3], json.dumps([z for z in gr if z not in w][:3])
                print(f"seed {seed}: {st}\n  after " + ";\n        ".join(before[-4:]) + f"\n  table {sts[0]}\n  minidb {got[:500]}\n  sqlite {json.dumps(w)[:500]}")
                break
    print(f"{total} statements ({fails} fail in both), {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
