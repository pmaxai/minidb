#!/usr/bin/env python3
"""Subqueries with WITH tables that run once per row of the query around them,
against sqlite3: tables read once or several times, by a subquery in FROM,
EXISTS or a join, that read each other; recursions up and down a tree, series,
split texts, with UNION, ORDER BY and LIMIT, that would not end but for their
reader's LIMIT; the row's columns in the first query, the steps, conditions and
limits; VALUES; as a value, in EXISTS, IN, ORDER BY, UPDATE and INSERT.

  tools/probe_with_again.py [--bin B] [--seed S] [--rounds N] [--queries N]"""
import argparse
import json
import random
import sqlite3
import subprocess
import sys
import time


def recursion(r, o):
    """(columns, the select): of a recursion named w that depends on row o."""
    c = r.choice
    start = c([f"SELECT {o}.id", f"SELECT {o}.par", f"SELECT id FROM n WHERE id = {o}.id", f"SELECT id FROM n WHERE par = {o}.id", f"SELECT id FROM n WHERE par = {o}.id AND k < 3"])
    kind = r.randint(0, 6)
    if kind == 0:
        return "id, d", f"{start.replace('SELECT id', 'SELECT id, 0').replace('.id', '.id, 0', 1) if ' FROM' not in start else start.replace('SELECT id', 'SELECT id, 0')} UNION ALL SELECT x.par, d + 1 FROM w JOIN n x ON x.id = w.id WHERE x.par IS NOT NULL{c(['', ' AND d < 3', f' AND x.id > {o}.k'])}" if " FROM" in start else \
               f"{start}, 0 UNION ALL SELECT x.par, d + 1 FROM w JOIN n x ON x.id = w.id WHERE x.par IS NOT NULL{c(['', ' AND d < 3', f' AND x.id > {o}.k'])}"
    if kind == 1:
        return "id", f"{start} {c(['UNION', 'UNION ALL'])} SELECT x.id FROM {c(['w JOIN n x ON x.par = w.id', 'n x JOIN w ON x.par = w.id', 'w, n AS x'])}{c(['', '', ' AND x.k <> 2'])}".replace("w, n AS x", "w, n AS x WHERE x.par = w.id").replace("w.id AND", "w.id AND")
    if kind == 2:
        return "i", f"SELECT {c(['1', f'{o}.k', '0'])} UNION ALL SELECT i + {c(['1', '2'])} FROM w WHERE i < {c([f'{o}.id', '5', f'{o}.k + 4'])}"
    if kind == 3:
        return "i", f"SELECT {o}.id UNION ALL SELECT i + 1 FROM w LIMIT {c(['3', f'{o}.k + 1', '1 OFFSET 2', '0'])}"
    if kind == 4:
        return "id, d", f"SELECT {o}.id, 0 UNION ALL SELECT x.id, d + 1 FROM w JOIN n x ON x.par = w.id {c(['ORDER BY 2 DESC', 'ORDER BY 2, 1 DESC', 'ORDER BY 1', 'ORDER BY 2 LIMIT 4'])}"
    if kind == 5:
        return "a, rest", f"SELECT '', {o}.s || ',' UNION ALL SELECT substr(rest, 1, instr(rest, ',') - 1), substr(rest, instr(rest, ',') + 1) FROM w WHERE rest <> ''"
    return "id", f"SELECT {o}.id UNION SELECT e.b FROM w JOIN e ON e.a = w.id"


def reader(r, cols, o, name="w", endless=False):
    c = r.choice
    one = cols.split(",")[0]
    if endless:
        return f"SELECT {one} FROM {name} {c(['', f'WHERE {one} % 3 = 0'])} LIMIT 1{c(['', ' OFFSET 2'])}"
    return c([f"SELECT count(*) FROM {name}", f"SELECT group_concat({one}, '/') FROM {name}", f"SELECT max({one}) FROM {name} WHERE {one} <> {o}.id",
              f"SELECT group_concat(s) FROM (SELECT x.s FROM {name} JOIN n x ON x.id = {name}.{one} ORDER BY {name}.{one} DESC, x.id)",
              f"SELECT {one} FROM {name} ORDER BY {one} DESC LIMIT 1", f"SELECT count(*) FROM {name} a, {name} b WHERE a.{one} < b.{one}",
              f"SELECT sum(x.k) FROM n x WHERE x.id IN (SELECT {one} FROM {name})", f"SELECT count(*) FROM n x WHERE EXISTS (SELECT 1 FROM {name} WHERE {name}.{one} = x.id)",
              f"SELECT count(DISTINCT x.par) FROM {name} LEFT JOIN n x ON x.id = {name}.{one}", f"SELECT {one} FROM {name} LIMIT 1 OFFSET 1",
              f"SELECT count(*) FROM (SELECT {one} FROM {name} UNION ALL SELECT id FROM n WHERE par = {o}.id)", f"SELECT min(r) FROM (SELECT row_number() OVER (ORDER BY {one}) + {one} AS r FROM {name})"])


def sub(r, o):
    c = r.choice
    k = r.randint(0, 9)
    if k < 5:
        cols, q = recursion(r, o)
        return f"WITH RECURSIVE w({cols}) AS ({q}) {reader(r, cols, o)}"
    if k == 5:
        return f"WITH RECURSIVE w(i) AS (SELECT {o}.id UNION ALL SELECT i + 1 FROM w) {reader(r, 'i', o, endless=True)}"
    if k == 6:
        q = c([f"SELECT id, k FROM n WHERE par = {o}.id", f"SELECT k AS id, count(*) AS k FROM n WHERE par {c(['=', '<'])} {o}.id GROUP BY k", f"SELECT id, k FROM n WHERE k = {o}.k ORDER BY id DESC LIMIT 3",
               f"SELECT DISTINCT k AS id, 1 AS k FROM n WHERE id > {o}.id", f"SELECT a AS id, b AS k FROM e WHERE a = {o}.id UNION {c(['', 'ALL '])}SELECT id, k FROM n WHERE par = {o}.id"])
        return f"WITH w AS {c(['', '', 'MATERIALIZED ', 'NOT MATERIALIZED '])}({q}) {reader(r, 'id', o)}"
    if k == 7:
        return (f"WITH w AS (SELECT id, k FROM n WHERE par = {o}.id), z{c(['', '(id, c)'])} AS (SELECT id, count(*) AS c FROM w GROUP BY {c(['id', 'k'])}) "
                + c([reader(r, "id", o, "z"), "SELECT count(*) FROM w, z", "SELECT count(*) FROM z WHERE c < (SELECT count(*) FROM w)", f"SELECT max(id) FROM (SELECT id FROM z UNION ALL SELECT {o}.k)"]))
    if k == 8:
        v = f"VALUES ({o}.id), ({o}.par), ({r.randint(0, 9)})"
        return c([f"SELECT max(v) FROM (SELECT {o}.id AS v UNION ALL SELECT {o}.par UNION ALL SELECT 3)", f"WITH w(v) AS ({v}) {reader(r, 'v', o)}", f"SELECT count(*) FROM n WHERE id IN ({v})",
                  f"WITH w(v) AS ({v}) SELECT sum(v) FROM w", f"SELECT count(*) FROM (SELECT id FROM n WHERE par = {o}.id UNION {v})"])
    return f"SELECT group_concat(id) FROM (WITH w AS (SELECT id FROM n WHERE par = {o}.id) SELECT id FROM w ORDER BY id DESC)"


def statement(r):
    k = r.randint(0, 11)
    q = sub(r, "t")
    if k < 7: return f"SELECT t.id, ({q}) FROM n t {r.choice(['', 'WHERE t.k < 3 ', 'WHERE t.id % 2 '])}ORDER BY 1"
    if k == 7: return f"SELECT t.id FROM n t WHERE ({q}) {r.choice(['> 2', 'IS NULL', '<> t.id'])} ORDER BY 1"
    if k == 8: return f"SELECT t.id FROM n t WHERE {r.choice(['', 'NOT '])}EXISTS ({q}) ORDER BY 1"
    if k == 9: return f"SELECT t.id FROM n t WHERE t.id {r.choice(['', 'NOT '])}IN ({q}) ORDER BY 1"
    if k == 10: return f"SELECT t.id, u.id FROM n t JOIN n u ON u.par = t.id WHERE t.id < 9 AND ({q}) IS NOT NULL ORDER BY ({sub(r, 'u')}), 1, 2"
    return f"SELECT k, max(({q})) FROM n t GROUP BY k ORDER BY 1"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--queries", type=int, default=60)
    a = ap.parse_args()
    asked = failed = bad = 0
    for i in range(a.rounds):
        r = random.Random(a.seed * 1000 + i)
        rows = r.choice([3, 12, 40, 150])
        setup = ["CREATE TABLE n(id INTEGER PRIMARY KEY, par INT, k INT, s TEXT)", "CREATE TABLE e(a INT, b INT)",
                 "INSERT INTO n VALUES " + ", ".join("(%d, %s, %d, '%s')" % (j, "NULL" if j == 1 else r.randint(1, j - 1), r.randint(0, 5), ",".join(r.choice("abcde") for _ in range(r.randint(1, 4)))) for j in range(1, rows + 1)),
                 "INSERT INTO e VALUES " + ", ".join("(%d, %d)" % (r.randint(1, rows), r.randint(1, rows)) for _ in range(rows))]
        if r.random() < 0.6: setup.append("CREATE INDEX n_par ON n(par)")
        qs = [statement(r) for _ in range(a.queries)]
        if r.random() < 0.5:
            # (a table of its own: one that the subquery reads, too, SQLite reads as it was at the first run where it makes an automatic index)
            setup += ["CREATE TABLE m(id INTEGER PRIMARY KEY, par INT, k INT, s TEXT)", "INSERT INTO m SELECT * FROM n"]
            qs += [f"UPDATE m SET k = coalesce(({sub(r, 'm')}), 0) % 6 WHERE id % 3 = 1", "SELECT * FROM m ORDER BY id", f"INSERT INTO e SELECT id, ({sub(r, 't')}) FROM n t WHERE id < 8", "SELECT count(*), sum(b) FROM e"]
        db = sqlite3.connect(":memory:", isolation_level=None)
        for s in setup: db.execute(s)
        until = [0]
        db.set_progress_handler(lambda: time.time() > until[0], 100000)
        wants = []
        for q in qs:
            until[0] = time.time() + 5
            try: wants.append([list(x) for x in db.execute(q)])
            except sqlite3.Error as e: wants.append(str(e))
        keep = [j for j, w in enumerate(wants) if w != "interrupted"]
        qs, wants = [qs[j] for j in keep], [wants[j] for j in keep]
        try: p = subprocess.run([a.bin, "--json"], input=";\n".join(setup + qs) + ";\n", capture_output=True, text=True, timeout=60)
        except subprocess.TimeoutExpired as e:
            done = len((e.stdout or b"").splitlines()) - len(setup)
            print("round %d: no end: %s" % (i, qs[done] if 0 <= done < len(qs) else done))
            bad += 1
            continue
        out = p.stdout.splitlines()[len(setup):]
        if len(out) != len(qs):
            print("seed %d, round %d: %d answers for %d queries\n%s" % (a.seed, i, len(out), len(qs), p.stderr[:3000]))
            bad += 1
        for q, want, line in zip(qs, wants, out):
            asked += 1
            got = json.loads(line)
            if isinstance(want, str) and not got["ok"]:
                failed += 1
                continue
            if got.get("rows", []) == want: continue
            bad += 1
            if bad <= 5: print("round %d: %s\n  minidb %s\n  sqlite %s" % (i, q, line[:400], str(want)[:400]))
    print("%d queries, %d fail in both, %d differ" % (asked, failed, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
