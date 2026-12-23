#!/usr/bin/env python3
"""Times everyday statements on large tables, minidb against Python's
sqlite3 (both in memory, the statement's second run counts), and lists
where minidb is slower. The answers are compared, too (as sets of rows
unless the statement has an ORDER BY).

usage: tools/everyday.py [--rows 1000000] [--bin ./minidb] [--all] [--only TEXT]"""
import argparse
import json
import os
import sqlite3
import subprocess
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SETUP = """CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day TEXT, amount REAL, status TEXT, note TEXT);
INSERT INTO o WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < {n}) SELECT i, (i * 7919) % {c}, date('2020-01-01', '+' || (i % 1500) || ' days'), ((i * 37) % 10000) / 100.0, CASE i % 5 WHEN 0 THEN 'open' WHEN 1 THEN 'paid' WHEN 2 THEN 'sent' WHEN 3 THEN NULL ELSE 'done' END, 'note ' || (i % 1000) || ' for order ' || i FROM s;
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT, vip INT);
INSERT INTO c WITH RECURSIVE s(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM s WHERE i < {c}) SELECT i, 'cust ' || i, 'city ' || (i % 100), i % 10 = 0 FROM s;
CREATE INDEX o_cust ON o (cust);
CREATE INDEX o_day ON o (day, status);
CREATE INDEX c_city ON c (city);"""

QUERIES = """SELECT count(*) FROM o
SELECT count(*) FROM o WHERE status = 'open'
SELECT count(*) FROM o WHERE status IS NULL
SELECT count(status) FROM o
SELECT count(DISTINCT status) FROM o
SELECT count(DISTINCT cust) FROM o
SELECT sum(amount), avg(amount), min(amount), max(amount) FROM o
SELECT count((SELECT name FROM c WHERE c.id = o.cust)) FROM o
SELECT count(*) FROM o WHERE amount > (SELECT avg(amount) FROM o p WHERE p.cust = o.cust) AND id < 100000
SELECT * FROM (SELECT id, cust, day FROM o) WHERE id = 500
WITH x AS (SELECT * FROM o WHERE status = 'open') SELECT count(*), sum(amount) FROM x WHERE cust = 5
SELECT o.id, c.name FROM o JOIN c ON c.id = o.cust ORDER BY o.day DESC, o.id DESC LIMIT 10
SELECT o.id, c.name FROM o JOIN c ON c.id = o.cust WHERE c.vip = 1 ORDER BY o.day, o.id LIMIT 10
SELECT o.id, c.name FROM o LEFT JOIN c ON c.id = o.cust WHERE o.status = 'open' ORDER BY o.day DESC, o.id LIMIT 10
SELECT max(id) FROM o
SELECT min(day), max(day) FROM o
SELECT max(day) FROM o WHERE cust = 77
SELECT * FROM o WHERE id = 500000
SELECT * FROM o WHERE id IN (5, 500, 50000, 500000)
SELECT * FROM o WHERE cust = 1234
SELECT count(*) FROM o WHERE cust IN (1, 2, 3, 4, 5)
SELECT * FROM o ORDER BY id DESC LIMIT 10
SELECT * FROM o ORDER BY id LIMIT 10 OFFSET 500000
SELECT * FROM o ORDER BY amount DESC, id LIMIT 10
SELECT * FROM o ORDER BY day LIMIT 10 OFFSET 100000
SELECT id FROM o ORDER BY note LIMIT 5
SELECT id, amount FROM o WHERE cust = 99 ORDER BY amount DESC LIMIT 3
SELECT * FROM o WHERE day = '2021-05-05' AND status = 'open' ORDER BY id LIMIT 20
SELECT count(*) FROM o WHERE day BETWEEN '2021-01-01' AND '2021-01-31'
SELECT count(*) FROM o WHERE day >= '2023-01-01' AND status = 'paid'
SELECT count(*) FROM o WHERE note LIKE '%order 77%'
SELECT count(*) FROM o WHERE note LIKE 'note 77 %'
SELECT count(*) FROM o WHERE note GLOB 'note 7*'
SELECT count(*) FROM o WHERE length(note) > 25
SELECT count(*) FROM o WHERE substr(day, 1, 4) = '2022'
SELECT count(*) FROM o WHERE strftime('%Y-%m', day) = '2022-03'
SELECT count(*) FROM o WHERE upper(status) = 'OPEN'
SELECT count(*) FROM o WHERE amount * 1.19 > 100
SELECT count(*) FROM o WHERE amount BETWEEN 10 AND 20 OR status = 'done'
SELECT count(*) FROM o WHERE coalesce(status, 'none') <> 'open'
SELECT status, count(*), sum(amount) FROM o GROUP BY status ORDER BY status
SELECT cust, count(*) AS n FROM o GROUP BY cust ORDER BY n DESC, cust LIMIT 10
SELECT cust, sum(amount) AS s FROM o GROUP BY cust HAVING s > 5900 ORDER BY s DESC, cust LIMIT 10
SELECT substr(day, 1, 7) AS m, sum(amount) FROM o GROUP BY m ORDER BY m
SELECT day, status, count(*) FROM o GROUP BY day, status ORDER BY day, status LIMIT 10
SELECT strftime('%Y', day) AS y, count(*) FROM o GROUP BY y ORDER BY y
SELECT DISTINCT status FROM o ORDER BY status
SELECT DISTINCT cust FROM o ORDER BY cust LIMIT 10
SELECT DISTINCT day, status FROM o ORDER BY day, status LIMIT 10
SELECT count(*) FROM o JOIN c ON c.id = o.cust WHERE c.vip = 1
SELECT c.city, sum(o.amount) FROM o JOIN c ON c.id = o.cust GROUP BY c.city ORDER BY c.city LIMIT 5
SELECT c.name, count(o.id) AS n FROM c LEFT JOIN o ON o.cust = c.id GROUP BY c.id ORDER BY n DESC, c.id LIMIT 5
SELECT c.name, o.amount FROM c JOIN o ON o.cust = c.id WHERE c.city = 'city 7' AND o.amount > 99.5 ORDER BY o.id LIMIT 10
SELECT count(*) FROM c WHERE NOT EXISTS (SELECT 1 FROM o WHERE o.cust = c.id)
SELECT count(*) FROM c WHERE id IN (SELECT cust FROM o WHERE amount > 99.9)
SELECT count(*) FROM o WHERE cust IN (SELECT id FROM c WHERE vip = 1)
SELECT count(*) FROM o WHERE cust NOT IN (SELECT id FROM c WHERE vip = 1)
SELECT name, (SELECT count(*) FROM o WHERE o.cust = c.id) AS n FROM c ORDER BY n DESC, id LIMIT 5
SELECT name, (SELECT max(amount) FROM o WHERE o.cust = c.id) AS m FROM c WHERE city = 'city 3' ORDER BY id LIMIT 5
SELECT o.id, c.name FROM o, c WHERE c.id = o.cust ORDER BY o.id DESC LIMIT 10
SELECT a.id, b.id FROM o a JOIN o b ON b.cust = a.cust AND b.id > a.id WHERE a.cust = 5 ORDER BY 1, 2 LIMIT 10
SELECT id, amount, sum(amount) OVER (ORDER BY id) AS r FROM o ORDER BY id LIMIT 10
SELECT cust, id, row_number() OVER (PARTITION BY cust ORDER BY amount DESC, id) AS r FROM o WHERE cust < 100 ORDER BY cust, r LIMIT 10
SELECT * FROM (SELECT id, cust, amount, rank() OVER (PARTITION BY cust ORDER BY amount DESC) AS r FROM o) WHERE r = 1 ORDER BY id LIMIT 10
SELECT day, sum(amount), sum(sum(amount)) OVER (ORDER BY day) FROM o GROUP BY day ORDER BY day LIMIT 10
SELECT id, lag(amount) OVER (ORDER BY id) FROM o WHERE cust = 3 ORDER BY id LIMIT 10
WITH t AS (SELECT cust, sum(amount) AS s FROM o GROUP BY cust) SELECT avg(s), max(s) FROM t
WITH t AS (SELECT cust, count(*) AS n FROM o GROUP BY cust) SELECT c.name, t.n FROM t JOIN c ON c.id = t.cust ORDER BY t.n DESC, c.id LIMIT 5
SELECT id FROM o WHERE cust = 5 UNION SELECT id FROM o WHERE cust = 6 ORDER BY 1 LIMIT 10
SELECT cust FROM o EXCEPT SELECT id FROM c ORDER BY 1 LIMIT 5
SELECT cust FROM o WHERE amount > 99 INTERSECT SELECT id FROM c WHERE vip = 1 ORDER BY 1 LIMIT 5
SELECT group_concat(id) FROM o WHERE cust = 7
SELECT sum(CASE WHEN status = 'open' THEN amount ELSE 0 END), sum(CASE WHEN status = 'paid' THEN amount ELSE 0 END) FROM o
SELECT CAST(amount / 10 AS INTEGER) AS b, count(*) FROM o GROUP BY b ORDER BY b
SELECT total(amount) FROM o WHERE cust % 2 = 0
SELECT count(*) FROM o WHERE id % 10 = 3 AND note LIKE '%5'
SELECT round(avg(amount), 2) FROM o WHERE day > '2022-01-01' AND cust < 5000
SELECT json_group_array(id) FROM o WHERE cust = 8
SELECT id FROM o WHERE (day, id) > ('2022-02-02', 1000) ORDER BY day, id LIMIT 10
SELECT printf('%.2f', sum(amount)) FROM o WHERE status IN ('open', 'paid')
SELECT * FROM o WHERE note = 'note 123 for order 500123'
SELECT count(*) FROM o WHERE cust > 100 AND cust < 200 AND amount > 50
SELECT status, max(amount), id FROM o GROUP BY status ORDER BY status
UPDATE o SET amount = amount + 1 WHERE cust = 5
UPDATE o SET status = 'late' WHERE status = 'open' AND day < '2020-02-01'
UPDATE o SET amount = amount * 1.01
UPDATE o SET note = 'x' WHERE id = 77
DELETE FROM o WHERE cust = 9
DELETE FROM o WHERE id % 100 = 1
DELETE FROM o WHERE id = 1234
INSERT INTO o SELECT id + 10000000, cust, day, amount, status, note FROM o WHERE cust < 1000"""


class Mini:
    def __init__(self, path):
        self.p = subprocess.Popen([path, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def run(self, sql):
        t = time.perf_counter()
        self.p.stdin.write((sql + ";\n").encode())
        self.p.stdin.flush()
        line = self.p.stdout.readline()
        d = time.perf_counter() - t
        g = json.loads(line)
        return d, g.get("rows", g.get("changes")) if g["ok"] else "error: " + g["error"]["message"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rows", type=int, default=1000000)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--all", action="store_true", help="list every statement")
    ap.add_argument("--only", default="", help="only statements with this text")
    a = ap.parse_args()
    con = sqlite3.connect(":memory:", isolation_level=None)
    m = Mini(a.bin)
    for s in SETUP.format(n=a.rows, c=max(10, a.rows // 100)).split(";\n"):
        con.execute(s.rstrip(";"))
        d, r = m.run(s.rstrip(";"))
        if isinstance(r, str):
            print(r, s)
    out = []
    for q in QUERIES.split("\n"):
        if a.only not in q:
            continue
        ts, tm = [], []
        runs = 1 if q.split()[0] in ("UPDATE", "DELETE", "INSERT") else 2
        for _ in range(runs):
            t = time.perf_counter()
            cur = con.execute(q)
            want = [list(x) for x in cur.fetchall()] if cur.description else cur.rowcount
            ts.append(time.perf_counter() - t)
            d, got = m.run(q)
            tm.append(d)
        if isinstance(want, list) and isinstance(got, list) and "ORDER BY" not in q:
            want, got = sorted(want, key=repr), sorted(got, key=repr)
        same = json.loads(json.dumps(want)) == got
        out.append((tm[-1] / max(ts[-1], 1e-9), tm[0], tm[-1], ts[-1], same, q, want, got))
    out.sort(key=lambda x: -x[0])
    print("  ratio    first     then   sqlite  (ms)")
    for ratio, first, then, s, same, q, want, got in out:
        if a.all or ratio > 1.2 and then > 0.0003 or not same or first > 5 * s and first > 0.005:
            print("%7.2f %8.2f %8.2f %8.2f %s %s" % (ratio, first * 1e3, then * 1e3, s * 1e3, " " if same else "DIFFERS", q[:150]))
            if not same:
                print("      sqlite %s\n      minidb %s" % (str(want)[:200], str(got)[:200]))
    print("%d statements, %d answers differ" % (len(out), sum(not x[4] for x in out)))


if __name__ == "__main__":
    main()
