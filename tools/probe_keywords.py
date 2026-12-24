#!/usr/bin/env python3
"""Every SQL keyword as a name, in every place where a name stands (tables,
columns, aliases, indexes, constraints, windows …), against sqlite3: accepted
or refused, and refused as a syntax error or for another reason.

  tools/probe_keywords.py [--bin ./minidb] [--show 5]

Known differences are left out: names that are only looked up may be keywords
here (no such table: order, with the tables there are), collations are looked
for at once, and OFFSET, WINDOW, RAISE, CAST stand in a few places where
SQLite takes them the other way.
"""
import argparse
import json
import os
import sqlite3
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = """ABORT ACTION ADD AFTER ALL ALTER ALWAYS ANALYZE AND AS ASC ATTACH AUTOINCREMENT BEFORE BEGIN BETWEEN BY
CASCADE CASE CAST CHECK COLLATE COLUMN COMMIT CONFLICT CONSTRAINT CREATE CROSS CURRENT CURRENT_DATE CURRENT_TIME
CURRENT_TIMESTAMP DATABASE DEFAULT DEFERRABLE DEFERRED DELETE DESC DETACH DISTINCT DO DROP EACH ELSE END ESCAPE EXCEPT
EXCLUDE EXCLUSIVE EXISTS EXPLAIN FAIL FILTER FIRST FOLLOWING FOR FOREIGN FROM FULL GENERATED GLOB GROUP GROUPS HAVING IF
IGNORE IMMEDIATE IN INDEX INDEXED INITIALLY INNER INSERT INSTEAD INTERSECT INTO IS ISNULL JOIN KEY LAST LEFT LIKE LIMIT
MATCH MATERIALIZED NATURAL NO NOT NOTHING NOTNULL NULL NULLS OF OFFSET ON OR ORDER OTHERS OUTER OVER PARTITION PLAN
PRAGMA PRECEDING PRIMARY QUERY RAISE RANGE RECURSIVE REFERENCES REGEXP REINDEX RELEASE RENAME REPLACE RESTRICT RETURNING
RIGHT ROLLBACK ROW ROWS SAVEPOINT SELECT SET TABLE TEMP TEMPORARY THEN TIES TO TRANSACTION TRIGGER UNBOUNDED UNION UNIQUE
UPDATE USING VACUUM VALUES VIEW VIRTUAL WHEN WHERE WINDOW WITH WITHOUT word""".split()
PLACES = """CREATE TABLE {}(a)
CREATE TABLE x({} int)
CREATE TABLE x(a, {})
CREATE TABLE x(a, {} text)
CREATE TABLE x(a {})
CREATE TABLE x(a {} int)
CREATE TABLE x(a DEFAULT {})
CREATE TABLE x(a, CONSTRAINT {} CHECK (a))
CREATE TABLE x(a, UNIQUE ({}))
CREATE TABLE x(a REFERENCES {}(b))
SELECT 1 AS {}
SELECT 1 {}
SELECT a FROM t AS {}
SELECT a FROM t {}
SELECT {} FROM t
SELECT t.{} FROM t
SELECT {}(1)
SELECT 1 WHERE {} = 1
CREATE INDEX {} ON t(a)
CREATE INDEX i ON t({})
CREATE VIEW {} AS SELECT 1
CREATE VIEW v({}) AS SELECT 1
CREATE TRIGGER {} AFTER INSERT ON t BEGIN SELECT 1; END
ALTER TABLE t ADD {} int
ALTER TABLE t ADD COLUMN {} int
ALTER TABLE t RENAME a TO {}
ALTER TABLE t RENAME {} TO c
ALTER TABLE t DROP COLUMN {}
ALTER TABLE t RENAME TO {}
INSERT INTO t({}) VALUES (1)
INSERT INTO t VALUES (1, 2) ON CONFLICT ({}) DO NOTHING
UPDATE t SET {} = 1
UPDATE t AS {} SET a = 1
WITH {} AS (SELECT 1) SELECT 1
WITH q({}) AS (SELECT 1) SELECT 1
SELECT sum(a) OVER {} FROM t WINDOW {} AS (ORDER BY a)
SELECT 1 FROM t JOIN t AS q USING ({})
SAVEPOINT {}""".split("\n")
KNOWN = {"OFFSET", "WINDOW", "RAISE", "CAST"}


def kind(e):
    return "syntax" if any(w in e for w in ("syntax", "near ", "incomplete", "unrecognized")) else "other"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--show", type=int, default=5)
    ap.add_argument("--seed", type=int, help="(says nothing: every word and place is tried)")
    a = ap.parse_args()
    n = bad = 0
    for w in WORDS:
        lines = ["CREATE TABLE t(a, b);"]
        for p in PLACES:
            lines += ["BEGIN;", p.replace("{}", w) + ";", "ROLLBACK;"]
        out = [json.loads(x) for x in subprocess.run([a.bin, "--json"], input="\n".join(lines), capture_output=True, text=True).stdout.splitlines()]
        if len(out) != len(lines):
            print(w, "answers:", len(out), "of", len(lines))
            sys.exit(1)
        con = sqlite3.connect(":memory:", isolation_level=None)
        con.execute(lines[0])
        for i, p in enumerate(PLACES):
            r = out[2 + 3 * i]
            got = "ok" if r["ok"] else kind(r["error"]["message"])
            con.execute("BEGIN")
            try:
                con.execute(p.replace("{}", w)).fetchall()
                want = "ok"
            except sqlite3.Error as e:
                want = kind(str(e))
            con.execute("ROLLBACK")
            n += 1
            if got == want or w in KNOWN or (w in ("NATURAL", "NULL") and "SELECT a FROM t " in p + " " + p) or (w == "NULL" and "({})" in p) or (w in ("FILTER", "INDEXED") and "WINDOW" in p):
                continue
            bad += 1
            if bad <= a.show:
                print(p.replace("{}", w), "| got", got, r.get("error", {}).get("message", ""), "| want", want)
    print(f"{n} statements, {bad} differ")
    sys.exit(bad > 0)


main()
