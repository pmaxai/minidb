#!/usr/bin/env python3
"""Changing a table still in the file must do what changing one in memory does.

A database file with tables of 4500 to 7000 rows (rowids given or not,
unique columns, indexes of several kinds with expressions, NOCASE and
partial ones, a CHECK, a generated column; foreign keys with all actions, a
tree, a table WITHOUT ROWID, triggers that change other tables and their own, a keyword index that
triggers keep).
Random INSERT, UPDATE and DELETE statements run once each on their own
in a fresh process, where only the rows they need are read (cold_write.c,
cold_index.c), and once inside BEGIN and COMMIT where the whole tables
were read first. Half of the batches are transactions: some statements after
BEGIN, reads between them, savepoints, COMMIT or ROLLBACK (cold_txn.c). Both
answers and both files must be equal afterwards, and pass integrity_check.

  tools/probe_cold_write.py [--bin ./minidb] [--rounds N] [--seed N]
"""
import argparse
import json
import os
import random
import re
import shutil
import sys
import tempfile

from probe_cold import ROOT, run


def setup(r):
    n = [r.randint(4500, 7000) for _ in range(6)]
    gen = lambda k: f"WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < {n[k]}) "
    auto = lambda: r.choice(["", "", "", " AUTOINCREMENT"])
    s = [f"CREATE TABLE a (id INTEGER PRIMARY KEY{auto()}, n INTEGER, t TEXT, r REAL CHECK (r IS NULL OR r > -5))",
         f"CREATE TABLE b (k INTEGER, v TEXT NOT NULL {r.choice(['', '', 'ON CONFLICT REPLACE '])}DEFAULT 'dflt', x)",
         "CREATE TABLE u (id INTEGER PRIMARY KEY, code TEXT UNIQUE, n INTEGER, m, UNIQUE (n, m))",
         "CREATE TABLE w (name TEXT PRIMARY KEY, n INTEGER, g INTEGER GENERATED ALWAYS AS (n * 2) STORED)",
         f"CREATE TABLE d (id INTEGER PRIMARY KEY{auto()}, n INTEGER, t TEXT COLLATE NOCASE UNIQUE)",
         gen(0) + f"INSERT INTO a SELECT x * {r.choice([1, 1, 3])} - {r.choice([0, 100])}, x * 7919 % 1000, 't' || (x % 91), x / 8.0 FROM s",
         gen(1) + "INSERT INTO b SELECT x % 50, 'v' || x, CASE x % 3 WHEN 0 THEN x WHEN 1 THEN x / 2.0 ELSE NULL END FROM s",
         gen(2) + "INSERT INTO u SELECT x, CASE WHEN x % 11 = 0 THEN NULL ELSE 'code' || (x * 7) END, x % 40, x / 40 FROM s",
         gen(3) + "INSERT INTO w (name, n) SELECT 'name-long-' || x, x % 300 FROM s",
         gen(4) + "INSERT INTO d SELECT x, x % 13, CASE WHEN x % 2 THEN 'Word' ELSE 'word' END || x FROM s",
         f"CREATE TABLE f (id INTEGER PRIMARY KEY, did INT REFERENCES d (id) {r.choice(['', 'ON DELETE CASCADE', 'ON DELETE SET NULL', 'ON UPDATE CASCADE', 'DEFERRABLE INITIALLY DEFERRED'])}, "
         "code TEXT REFERENCES u (code), n INT)",
         gen(5) + "INSERT INTO f SELECT x, CASE x % 9 WHEN 0 THEN NULL ELSE x * 7 % 4400 + 1 END, CASE x % 50 WHEN 1 THEN 'code' || (x * 7) END, x % 70 FROM s"]
    s += [i for i in ["CREATE INDEX f_did ON f (did)", "CREATE INDEX f_code ON f (code)"] if r.random() < 0.7]
    s += [i for i in ["CREATE INDEX a_n ON a (n)", "CREATE INDEX a_t ON a (t, n)", "CREATE INDEX b_k ON b (k, x)", "CREATE INDEX u_n ON u (n)",
                      "CREATE UNIQUE INDEX b_v ON b (v)", "CREATE UNIQUE INDEX a_id ON a (r)",
                      "CREATE UNIQUE INDEX w_low ON w (lower(name))", "CREATE UNIQUE INDEX u_half ON u (code COLLATE NOCASE) WHERE m > 50",
                      "CREATE UNIQUE INDEX b_two ON b (k, lower(v)) WHERE x IS NOT NULL", "CREATE UNIQUE INDEX a_sum ON a (n + id, t) WHERE n > 20",
                      "CREATE INDEX b_some ON b (v) WHERE k = 7", "CREATE INDEX a_off ON a (abs(n - 500))", "CREATE INDEX d_low ON d (lower(t), n)"]
          if r.random() < 0.5]
    # a tree, and a table whose rows go by several ways when a row of d does
    s += [f"CREATE TABLE e (id INTEGER PRIMARY KEY, up INT REFERENCES e (id) {r.choice(['', 'ON DELETE CASCADE', 'ON DELETE SET NULL', 'DEFERRABLE INITIALLY DEFERRED'])}, "
          f"did INT REFERENCES d (id) {r.choice(['ON DELETE CASCADE', 'ON DELETE SET NULL ON UPDATE CASCADE', 'ON DELETE RESTRICT', 'ON UPDATE SET NULL', ''])}, "
          f"fid INT REFERENCES f (id) {r.choice(['ON DELETE CASCADE', 'ON DELETE CASCADE', 'ON DELETE SET NULL', 'ON UPDATE CASCADE'])}, n INT)",
          gen(5) + f"INSERT INTO e SELECT x, CASE WHEN x > 9 THEN {r.choice(['x / 3', 'x - 5', '1 + x % 9'])} END, CASE x % {r.choice([1, 7])} WHEN 0 THEN x * 3 % 4400 + 1 END, "
          "CASE x % 4 WHEN 1 THEN x * 5 % 4400 + 1 END, x % 50 FROM s"]
    s += [f"CREATE TABLE g (did INT REFERENCES d (id) {r.choice(['', 'ON DELETE CASCADE', 'ON UPDATE CASCADE'])}, name TEXT, v {r.choice(['', 'UNIQUE'])}, n INT, PRIMARY KEY ({r.choice(['did, name', 'did DESC, name', 'name COLLATE NOCASE, did'])})) WITHOUT ROWID",
          gen(5) + "INSERT INTO g SELECT x * 7 % 4000 + 1, 'g' || (x % 60), x, x % 40 FROM s"]
    s += [i for i in ["CREATE INDEX g_n ON g (n)", "CREATE INDEX g_did ON g (did)"] if r.random() < 0.6]
    s += [i for i in ["CREATE INDEX e_up ON e (up)", "CREATE INDEX e_did ON e (did, n)", "CREATE INDEX e_fid ON e (fid)"] if r.random() < 0.7]
    s += [i for i in ["CREATE TRIGGER d_in BEFORE INSERT ON d WHEN new.n > 30 BEGIN UPDATE u SET n = n + 1 WHERE id = new.n; END",
                      "CREATE TRIGGER a_out AFTER DELETE ON a WHEN old.id > 4000 BEGIN INSERT INTO b (k, v) VALUES (old.id, 'gone' || old.id); END",
                      "CREATE TRIGGER w_up AFTER UPDATE OF n ON w BEGIN DELETE FROM b WHERE rowid = old.rowid; INSERT INTO a (n, t) VALUES (new.n, 'w' || new.rowid); END"]
          if r.random() < 0.15]
    busy = r.choice([0, 0, 0.15, 0.4])
    s += [i for i in TRIGGERS if r.random() < busy]
    if r.random() < 0.3: # (the usual way to keep a keyword index of a table)
        s += ["CREATE VIRTUAL TABLE a_ft USING fts5(t, r, content='a', content_rowid='id')", "INSERT INTO a_ft (a_ft) VALUES ('rebuild')",
              "CREATE TRIGGER ft_in AFTER INSERT ON a BEGIN INSERT INTO a_ft (rowid, t, r) VALUES (new.id, new.t, new.r); END",
              "CREATE TRIGGER ft_out AFTER DELETE ON a BEGIN INSERT INTO a_ft (a_ft, rowid, t, r) VALUES ('delete', old.id, old.t, old.r); END",
              "CREATE TRIGGER ft_up AFTER UPDATE ON a BEGIN INSERT INTO a_ft (a_ft, rowid, t, r) VALUES ('delete', old.id, old.t, old.r); "
              "INSERT INTO a_ft (rowid, t, r) SELECT new.id, new.t, new.r; END"]
    return s


# Triggers that keep other tables, or their own one, up to date, or say no.
TRIGGERS = [
    "CREATE TRIGGER t1 AFTER INSERT ON f WHEN new.did IS NOT NULL BEGIN UPDATE d SET n = n + 1 WHERE id = new.did; END",
    "CREATE TRIGGER t2 AFTER DELETE ON f BEGIN UPDATE d SET n = n - 1 WHERE id = old.did; UPDATE a SET n = n + 1 WHERE id = old.id; END",
    "CREATE TRIGGER t3 AFTER UPDATE ON d WHEN new.n % 3 = 0 BEGIN INSERT INTO b (k, v, x) VALUES (new.n, 'd' || new.id || '.' || (SELECT count(*) FROM b WHERE k = new.n), old.n); END",
    "CREATE TRIGGER t4 AFTER UPDATE OF t ON a BEGIN UPDATE a SET n = coalesce(n, 0) + 1 WHERE id = new.id; END",
    "CREATE TRIGGER t5 BEFORE UPDATE ON u WHEN new.n = 7 BEGIN SELECT RAISE(ABORT, 'no sevens'); END",
    "CREATE TRIGGER t6 BEFORE DELETE ON u WHEN old.n = 5 BEGIN SELECT RAISE(IGNORE); END",
    "CREATE TRIGGER t7 AFTER INSERT ON b WHEN new.k = 11 BEGIN SELECT RAISE(FAIL, 'eleven'); END",
    "CREATE TRIGGER t8 AFTER INSERT ON d BEGIN DELETE FROM d WHERE id = new.id - 1000; UPDATE d SET n = (SELECT max(n) FROM d WHERE id < 50) WHERE id = new.id; END",
    "CREATE TRIGGER t9 BEFORE UPDATE OF n ON a WHEN (SELECT count(*) FROM a WHERE n = new.n) > 5 BEGIN DELETE FROM b WHERE k = new.n AND rowid < 90; END",
    "CREATE TRIGGER t10 AFTER DELETE ON b BEGIN INSERT OR IGNORE INTO w (name, n) VALUES ('of-b-' || old.k, old.rowid); END",
    "CREATE TRIGGER t11 AFTER INSERT ON w BEGIN INSERT OR REPLACE INTO u (id, code, n, m) VALUES (new.rowid, 'w' || new.name, 70, new.rowid); END",
    "CREATE TRIGGER t12 AFTER UPDATE ON e BEGIN INSERT INTO b (k, v) SELECT n, 'e' || id || ',' || new.n FROM e WHERE up = new.id AND id < 60; END",
    "CREATE TRIGGER t13 AFTER DELETE ON e BEGIN UPDATE f SET n = 0 WHERE id = old.fid; END",
    "CREATE TRIGGER t15 AFTER UPDATE ON g BEGIN UPDATE a SET n = new.n WHERE id = new.did; INSERT OR IGNORE INTO g VALUES (new.did, new.name || '~', NULL, 0); END",
    "CREATE TRIGGER t16 AFTER INSERT ON g WHEN new.n = 7 BEGIN DELETE FROM g WHERE did = new.did AND name = 'g1'; INSERT INTO b (k, v) VALUES (new.n, 'g' || new.did || new.name); END",
    "CREATE TRIGGER t17 AFTER DELETE ON d BEGIN INSERT OR REPLACE INTO g VALUES (old.id, 'was', NULL, old.n); END",
    "CREATE TRIGGER t14 BEFORE INSERT ON e WHEN new.n > 40 BEGIN UPDATE e SET n = n + 1 WHERE id = new.up; END",
]


TABLES = {"a": ["id", "n", "t", "r"], "b": ["rowid", "k", "v", "x"], "u": ["id", "code", "n", "m"], "w": ["rowid", "name", "n"],
          "d": ["id", "n", "t"], "f": ["id", "did", "code", "n"], "e": ["id", "up", "did", "fid", "n"]}


def rowid(r, top=7000):
    return r.choice([str(r.randint(-120, top)), str(r.randint(1, 4500)), str(r.randint(1, 4500)), str(r.randint(4400, 7100))])


def value(r, col):
    if r.random() < 0.06:
        return r.choice(["NULL", "'text'", "1.5", "-9", "x'00'", "9223372036854775807", "1/0"])
    if col in ("id", "rowid"):
        return r.choice([rowid(r), rowid(r), "NULL", str(r.randint(7000, 30000))])
    if col in ("up", "did", "fid"):
        return r.choice([str(r.randint(1, 4400)), str(r.randint(1, 4400)), str(r.randint(1, 60)), "NULL", rowid(r)])
    if col == "code":
        return r.choice([f"'code{r.randint(1, 8000)}'", f"'CODE{r.randint(1, 5000) * 7}'", f"'code{r.randint(1, 5000) * 7}'", f"'new{r.randint(1, 99999)}'"])
    if col == "v":
        if r.random() < 0.15: # (OR REPLACE makes the default of NULL, which may be there)
            return r.choice(["NULL", "NULL", "'dflt'"])
        return r.choice([f"'v{r.randint(1, 6000)}'", f"'V{r.randint(1, 6000)}'", f"'fresh{r.randint(1, 99999)}'"])
    if col == "name":
        return r.choice([f"'name-long-{r.randint(1, 6000)}'", f"'Name-Long-{r.randint(1, 6000)}'", f"'fresh{r.randint(1, 99999)}'"])
    if col == "t":
        return r.choice([f"'word{r.randint(1, 6000)}'", f"'fresh{r.randint(1, 99999)}'"])
    if col == "m":
        return str(r.randint(0, 200))
    if col == "r":
        return f"{r.randint(-6 * 8, 900 * 8) / 8}"
    return str(r.randint(0, 60))


def inner(r, t, k=None):
    """A subquery's value: of any table, the one that is changed too, often for
    each row (t's), sometimes through WITH's table (cte)."""
    o = r.choice(list(TABLES))
    c = r.choice([x for x in TABLES[o] if x != "rowid"])
    own = {"a": "a.id", "b": "b.rowid", "u": "u.id", "w": "w.rowid", "d": "d.id", "f": "f.id", "e": "e.id"}[t]
    return r.choice([f"(SELECT max(z.{c}) FROM {o} z WHERE z.rowid < {r.randint(1, 5000)})", f"(SELECT count(*) FROM {o} z WHERE z.rowid <= {own} AND z.rowid > {own} - 5)",
                     f"(SELECT z.{c} FROM {o} z WHERE z.rowid = {own} + {r.randint(0, 3)})", f"(SELECT min(z.n) FROM a z WHERE z.n > {r.randint(0, 900)})"])


def where(r, t):
    cols = TABLES[t]
    key = cols[0]
    k = r.random()
    if r.random() < 0.12:
        o = r.choice(list(TABLES))
        few = f"SELECT z.rowid FROM {o} z WHERE {r.choice(['z.rowid IN (' + ', '.join(rowid(r) for _ in range(4)) + ')', 'z.n = ' + str(r.randint(0, 40)) if o != 'b' else 'z.k = 7'])}"
        c = r.choice(cols[1:])
        return r.choice([f"{key} IN ({few})", f"{key} IN ({few}) AND {c} IS NOT NULL", f"{key} = {inner(r, t)}", f"{c} > {inner(r, t)} AND {key} < {r.randint(1, 900)}",
                         f"{key} NOT IN ({few}) AND {key} < 50", f"EXISTS ({few} AND z.rowid = {t}.rowid)", f"{key} BETWEEN 10 AND {inner(r, t)}"])
    if k < 0.3:
        s = f"{key} = {rowid(r)}"
    elif k < 0.4:
        s = f"{key} IN ({', '.join(rowid(r) for _ in range(r.randint(1, 5)))})"
    elif k < 0.6:
        lo = r.randint(-120, 7000)
        s = f"{key} BETWEEN {lo} AND {lo + r.choice([0, 3, 60, 900])}"
    elif k < 0.7:
        s = r.choice([f"{key} > {r.randint(4000, 7100)}", f"{key} > {r.randint(6000, 30000)}", f"{key} >= (SELECT max(rowid) - {r.choice([0, 0, 3, 70])} FROM {t})"])
    elif k < 0.9:
        c = r.choice(cols[1:])
        s = f"{c} = {value(r, c)}"
    else:
        c = r.choice(cols[1:])
        s = r.choice([f"{c} IS NULL", f"{c} > {value(r, c)}", f"{c} LIKE '%7'", f"{key} < 40 OR {c} = {value(r, c)}"])
    if r.random() < 0.2:
        c = r.choice(cols[1:])
        s += f" AND {c} {r.choice(['>', '<', '<>'])} {value(r, c)}"
    return s


def ret(r, t):
    return r.choice(["", "", "", f" RETURNING {TABLES[t][0]}", " RETURNING rowid, *"])


def upsert(r, t):
    """ON CONFLICT … for one or two of t's keys (some are no key in every file)."""
    cols = TABLES[t]
    keys = {"a": ["(id)", "(r)"], "b": ["(v)"], "u": ["(id)", "(code)", "(n, m)"], "w": ["(name)", "(lower(name))"], "d": ["(id)", "(t)"], "f": ["(id)"], "e": ["(id)"]}[t]
    s = ""
    for key in r.sample(keys, r.choice([1, 1, min(2, len(keys))])):
        c = r.choice(cols)
        to = r.choice([f"excluded.{c}", value(r, c), f"{t}.{c}", f"coalesce(excluded.{c}, {t}.{c})", f"excluded.{r.choice(cols)}"])
        s += f" ON CONFLICT {key} DO " + r.choice(["NOTHING", f"UPDATE SET {c} = {to}", f"UPDATE SET {c} = {to}", f"UPDATE SET {c} = {to}, {cols[-1]} = {value(r, cols[-1])}",
                                                  f"UPDATE SET {c} = {to} WHERE {t}.{r.choice(cols)} <> {value(r, cols[-1])}"])
    if r.random() < 0.15:
        s += f" ON CONFLICT DO UPDATE SET {cols[-1]} = {value(r, cols[-1])}"
    return s


def write_g(r):
    """A change of the table WITHOUT ROWID."""
    did, name = (lambda: str(r.choice([r.randint(1, 4000), r.randint(1, 4100), r.randint(-3, 5)]))), (lambda: f"'{r.choice(['g', 'g', 'G', 'h'])}{r.randint(0, 61)}'")
    v = lambda: r.choice([str(r.randint(1, 7000)), str(r.randint(7000, 99999)), "NULL", "'x'"])
    where = r.choice([f"did = {did()}", f"did = {did()} AND name = {name()}", f"name = {name()} AND did < 300", f"did BETWEEN {did()} AND {did()} AND n = 5", f"n = {r.randint(0, 45)}", f"v = {v()}",
                      f"did IN ({did()}, {did()}, {did()})"])
    how = r.choice(["", "", "", " OR IGNORE", " OR REPLACE", " OR ABORT", " OR FAIL"])
    end = r.choice(["", "", "", " RETURNING *"])
    k = r.random()
    if k < 0.45:
        rows = ", ".join(f"({did()}, {name()}, {v()}, {r.randint(0, 45)})" for _ in range(r.choice([1, 1, 2, 8])))
        up = r.choice(["", "", " ON CONFLICT DO NOTHING", " ON CONFLICT (did, name) DO UPDATE SET n = excluded.n, v = g.v", " ON CONFLICT (did, name) DO UPDATE SET v = excluded.v"])
        return f"INSERT{'' if up else how} INTO g VALUES {rows}{up}{end}"
    if k < 0.75:
        s = r.choice(["n = n + 1", f"v = {v()}", f"n = {r.randint(0, 45)}", f"name = name || 'z'", f"did = did + {r.choice([1, -1, 5000])}", f"did = {did()}"])
        return f"UPDATE{how} g SET {s} WHERE {where}{end}"
    return f"DELETE FROM g WHERE {where}{end}"


def write(r):
    if r.random() < 0.13:
        return write_g(r)
    t = r.choice(list(TABLES))
    cols = TABLES[t]
    how = r.choice(["", "", "", " OR IGNORE", " OR REPLACE", " OR REPLACE", " OR ABORT", " OR FAIL", " OR ROLLBACK"])
    k = r.random()
    if k < 0.45:
        use = [c for c in cols if r.random() < 0.8] or cols[:2]
        rows = r.choice([1, 1, 1, 2, 5, 30])
        s = f"INSERT{how} INTO {t} ({', '.join(use)}) VALUES " + ", ".join(
            f"({', '.join(value(r, c) if r.random() < 0.97 else inner(r, t) if '.' not in t else value(r, c) for c in use)})" for _ in range(rows))
        if r.random() < 0.25: # (rows of a query, often of the same table)
            o = r.choice([t, r.choice(list(TABLES))])
            with_, src = r.choice([("", o), ("", o), (f"WITH q AS (SELECT rowid AS r, * FROM {o} WHERE rowid < {r.randint(1, 6000)}) ", "q")])
            pick = lambda c: r.choice([value(r, c), c if c in TABLES[o] else value(r, c), f"{c} || 'y'" if c in ("code", "v", "t", "name") and c in TABLES[o] else value(r, c)])
            of = "r" if src == "q" else "rowid"
            s = (f"{with_}INSERT{how} INTO {t} ({', '.join(use)}) SELECT {', '.join(pick(c) for c in use)} FROM {src} "
                 f"WHERE {of} {r.choice(['=', '<', 'BETWEEN 30 AND'])} {r.choice([r.randint(1, 60), r.randint(1, 60), r.randint(1, 3000)])} ORDER BY {of}")
        if r.random() < 0.05 and "id" in use:
            s += " ON CONFLICT DO NOTHING"
        elif r.random() < 0.25:
            s = s.replace(f"INSERT{how}", "INSERT", 1) + upsert(r, t)
        return s + ret(r, t)
    if k < 0.75:
        use = r.sample(cols, r.choice([1, 1, 2]))
        sets = ", ".join(f"{c} = " + r.choice([value(r, c), f"{c} + 1" if c not in ("code", "v", "t", "name") else f"{c} || 'x'", value(r, c)])
                         for c in use)
        if r.random() < 0.15:
            sets = f"{use[0]} = {inner(r, t)}"
        s = f"UPDATE{how} {t} SET {sets}" + (f" WHERE {where(r, t)}" if r.random() < 0.95 else "")
        if r.random() < 0.2: # (one partner for each row)
            o = r.choice(list(TABLES))
            c = r.choice([x for x in TABLES[o] if x != "rowid"])
            end = r.choice(["", f" AND z.rowid < {r.randint(1, 7000)}", f" AND {t}.rowid IN ({rowid(r)}, {rowid(r)}, {rowid(r)})", f" AND z.{c} = {value(r, c)}"])
            s = f"UPDATE{how} {t} SET {use[0]} = {r.choice(['z.' + c, 'z.rowid', value(r, use[0])])} FROM {o} z WHERE z.rowid = {t}.rowid{r.choice(['', ' + 1', ' - 7'])}{end}"
        return s + ret(r, t)
    return f"DELETE FROM {t}" + (f" WHERE {where(r, t)}" if r.random() < 0.98 else "") + ret(r, t)


def read(r):
    t = r.choice(list(TABLES))
    c = r.choice(TABLES[t])
    if r.random() < 0.3:
        o = r.choice(list(TABLES))
        return r.choice([f"SELECT count(*) FROM {t}", f"SELECT x.rowid, y.rowid, y.{r.choice(TABLES[o])} FROM {t} x JOIN {o} y ON y.rowid = x.rowid + 1 WHERE x.rowid IN ({rowid(r)}, {rowid(r)}) ORDER BY 1",
                         f"SELECT rowid, {inner(r, t)} FROM {t} WHERE rowid BETWEEN 50 AND 53 ORDER BY rowid", f"SELECT x.rowid FROM {t} x LEFT JOIN {o} y ON y.rowid = x.rowid WHERE y.rowid IS NULL ORDER BY 1 LIMIT 7",
                         f"SELECT did, count(*) FROM f WHERE did IN ({r.randint(1, 4400)}, {r.randint(1, 4400)}) GROUP BY did ORDER BY did"])
    return r.choice([f"SELECT count(*), max(rowid), min({c}) FROM {t}", f"SELECT rowid, * FROM {t} WHERE {where(r, t)} ORDER BY rowid LIMIT 50",
                     f"SELECT rowid, {c} FROM {t} ORDER BY rowid DESC LIMIT 5", f"SELECT rowid FROM {t} ORDER BY {c}, rowid LIMIT 5"])


# (no stand-in for a statement that lists tables: they are read whole)
WARM = [f"DELETE FROM {t} WHERE EXISTS (SELECT 1 FROM sqlite_master WHERE 0)" for t in [*TABLES, "g"]]


def transaction(r):
    """What stands between BEGIN and the end, and the end."""
    s, open_, t = [], 0, None
    for _ in range(r.choice([2, 3, 5, 8, 20])):
        k = r.random()
        if k < 0.08:
            s.append("SAVEPOINT p")
            open_ += 1
        elif k < 0.16 and open_:
            how = r.choice(["ROLLBACK TO p", "RELEASE p"])
            s.append(how)
            open_ -= how == "RELEASE p"
        elif k < 0.2:
            o = r.choice(list(TABLES))
            s.append(r.choice([f"CREATE INDEX IF NOT EXISTS late{r.randint(1, 3)} ON {o} ({r.choice([x for x in TABLES[o] if x != 'rowid'])})", f"DROP INDEX IF EXISTS late{r.randint(1, 3)}",
                               f"CREATE TEMP TABLE IF NOT EXISTS kept AS SELECT * FROM {o} WHERE rowid < 9", "PRAGMA integrity_check", f"WITH q AS (SELECT * FROM {o} WHERE rowid < 60) SELECT count(*) FROM q"]))
        elif k < 0.25: # the last rows go, and the next one gets their number
            t = r.choice(list(TABLES))
            use = TABLES[t][1:]
            s.append(f"DELETE FROM {t} WHERE rowid > {r.choice([4000, 5000, 6900, 4499])}" + ret(r, t))
            s.append(f"INSERT INTO {t} ({', '.join(use)}) VALUES ({', '.join(value(r, c) for c in use)})" + ret(r, t))
        elif k < 0.8:
            q = write(r)
            while t and r.random() < 0.6 and f" {t} " not in q: # (often the same table)
                q = write(r)
            if " g " in q:
                s.append(q)
                continue
            t = q.split(" FROM ")[1].split()[0] if q.startswith("DELETE") else q.split(" INTO ")[1].split()[0] if " INTO " in q else q.split(" SET ")[0].split()[-1]
            if " OR ROLLBACK" in q:
                q = q.replace(" OR ROLLBACK", "")
            s.append(q)
        else:
            s.append(read(r))
    return s, r.choice(["COMMIT", "COMMIT", "COMMIT", "ROLLBACK"])


def other_order(q, p, s):
    """RETURNING gives its rows in the order they were found in, by the rowids
    or by an index: which one takes fewer rows is judged by the rows at hand."""
    if "RETURNING" not in q or '"rows"' not in p or '"rows"' not in s:
        return False
    return sorted(map(json.dumps, json.loads(p)["rows"])) == sorted(map(json.dumps, json.loads(s)["rows"]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--batches", type=int, default=60)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    total = errors = 0
    dump = [f"SELECT rowid, * FROM {t} ORDER BY rowid" for t in TABLES] + ["SELECT * FROM sqlite_sequence", "SELECT * FROM g ORDER BY did, name"]
    words = ["SELECT count(*), sum(rowid) FROM a_ft", "SELECT rowid FROM a_ft WHERE a_ft MATCH 't5* OR w7' ORDER BY rowid"]
    with tempfile.TemporaryDirectory() as tmp:
        for seed in range(a.seed, a.seed + a.rounds):
            r = random.Random(seed)
            one, two = os.path.join(tmp, "one.db"), os.path.join(tmp, "two.db")
            for f in (one, two):
                if os.path.exists(f):
                    os.unlink(f)
            out = run(a.bin, one, setup(r))
            if not out or any('"ok": false' in x[:12] for x in out):
                print(f"seed {seed}: setup failed:", [x for x in out or [] if '"ok": false' in x])
                return 1
            shutil.copy(one, two)
            all_ = dump + (words if any("a_ft" in q for q in setup(random.Random(seed))) else [])
            for batch in range(a.batches):
                keys = "PRAGMA foreign_keys = " + r.choice(["OFF", "OFF", "ON"])
                if r.random() < 0.5:
                    sql, end = transaction(r)
                    x = run(a.bin, one, [keys, "BEGIN"] + sql + [end])
                    y = run(a.bin, two, [keys, "BEGIN"] + WARM + sql + [end])
                    x, y = x and x[2:], y and [""] + [z for q in y[2 + len(WARM):] for z in (q, "", "")]
                    sql.append(end)
                else:
                    sql = [write(r) if r.random() < 0.75 else read(r) for _ in range(r.choice([1, 1, 1, 2, 4]))]
                    x = run(a.bin, one, [keys] + sql)
                    y = run(a.bin, two, [keys, "BEGIN"] + WARM + ["COMMIT"] + sql)
                    x, y = x and x[1:], y and [""] + [z for q in y[3 + len(WARM):] for z in (q, "", "")]
                if x is None or y is None:
                    print(f"seed {seed} batch {batch}: {sql}\n  {'cold' if x is None else 'warm'} died")
                    return 1
                for q, p, s in zip(sql, x, y[1::3]):
                    # (which of two rows that are both there twice, or of two keys without a parent, is named depends on the way they are found)
                    p, s = (re.sub(r'"line": \d+|already has a row with [^"]*|a row of \w+ would have [^"]*', "", o) for o in (p, s))
                    total += 1
                    errors += p.startswith('{"ok": false')
                    if p != s and not other_order(q, p, s):
                        print(f"seed {seed} batch {batch}: {q}\n  cold {p[:400]}\n  warm {s[:400]}")
                        return 1
                if batch % 6 == 5 or batch == a.batches - 1:
                    x, y = (run(a.bin, f, all_ + ["PRAGMA integrity_check"]) for f in (one, two))
                    if x != y or '["ok"]' not in x[-1]:
                        print(f"seed {seed} batch {batch}: files differ, integrity {x[-1]} {y[-1]}")
                        for t, p, s in zip(TABLES, x, y):
                            if p != s:
                                i = next((i for i in range(min(len(p), len(s))) if p[i] != s[i]), 0)
                                print(f"  {t}: cold …{p[max(0, i - 60):i + 80]}…\n  {t}: warm …{s[max(0, i - 60):i + 80]}…")
                        return 1
    print(f"{total} statements ({errors} errors), 0 differ")
    return 0


if __name__ == "__main__":
    sys.exit(main())
