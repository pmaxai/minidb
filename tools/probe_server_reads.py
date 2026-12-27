#!/usr/bin/env python3
"""Many clients of ./minidb serve run the same reading statements at the same
moment, right after a change of the tables: so all of them build what is
made on demand (column indexes, automatic indexes, column copies, sets of
keys, row lists) at once. Every answer must equal sqlite3's. With
./minidb-threads (./build.sh threads) every data race is reported.

usage: tools/probe_server_reads.py [--bin B] [--clients N] [--rounds N] [--rows N] [--seed S]
Exit 1 on a difference, a data race or an exit code of the server other than 0."""
import argparse
import json
import os
import random
import re
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading

from probe_server import Client, ROOT

SETUP = ["CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day TEXT, amount REAL, status TEXT, note TEXT)",
         "CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT, vip INT)",
         "CREATE TABLE p (k TEXT, v, w INT)",
         "CREATE INDEX o_cust ON o (cust)", "CREATE INDEX o_day ON o (day, status)", "CREATE VIRTUAL TABLE f USING fts5(body, more)",
         "CREATE TABLE g (no INT, label TEXT)"]
# (only minidb has these; each answer has to be that of the same statement with the distance d as max(d, d), which nothing recognises)
VECTORS = ["CREATE TABLE v (id INTEGER PRIMARY KEY, kind INT, e VECTOR(6))", "CREATE INDEX v_kind ON v (kind)"]
D = "vec_distance_cosine(a.e, b.e)"


def near(r):
    a = r.randrange(60)
    return [
        "SELECT a.id, b.id FROM v a JOIN v b ON b.kind = a.kind AND a.id < b.id ORDER BY D, a.id, b.id LIMIT 5",
        "SELECT count(*), sum(b.id) FROM v a JOIN v b ON b.kind = a.kind AND a.id < b.id WHERE D < 0.05",
        "SELECT a.id, b.id, min(D) FROM v a JOIN v b ON b.kind = a.kind AND b.id <> a.id WHERE a.id < 90 GROUP BY a.id ORDER BY 1",
        "SELECT count(*) FROM v a WHERE EXISTS (SELECT 1 FROM v b WHERE b.kind = a.kind AND b.id < a.id AND D < 0.03)",
        f"SELECT b.id FROM v a JOIN v b ON b.id <> a.id WHERE a.id = {a + 1} ORDER BY D, b.id LIMIT 7",
        "SELECT a.id, (SELECT b.id FROM v b WHERE b.id <> a.id ORDER BY D, b.id LIMIT 1) FROM v a WHERE a.id < 50",
    ]
WORDS = ["red", "green", "blue", "big", "small", "old", "new", "car", "house", "tree", "sky", "sea"]


def words(r, n):
    return " ".join(r.choices(WORDS, [1 / (i + 1) for i in range(len(WORDS))], k=n))


def phrases(r):
    """Keyword searches, each client in an order of its own (every pair of words is found once, then all are)."""
    out = []
    for _ in range(14):
        q = r.choice([f'"{words(r, 2)}"', f'"{words(r, 2)}"', f'"{words(r, 3)}"', f'"{words(r, 2)}" OR {words(r, 1)}', f'{words(r, 1)} NOT "{words(r, 2)}"', "s*"])
        out.append(r.choice([f"SELECT count(*), sum(rowid) FROM f WHERE f MATCH '{q}'", f"SELECT rowid, round(rank, 6) FROM f WHERE f MATCH '{q}' ORDER BY rank, rowid LIMIT 5"]))
    return out


def order(r, i, customers):
    status = r.choice(["'open'", "'paid'", "'a longer status'", "NULL"])
    return "(%d, %d, '2026-%02d-%02d', %s, %s, 'note %d')" % (
        i, r.randrange(customers), r.randint(1, 12), r.randint(1, 28), r.randint(0, 9999) / 100, status, r.randrange(50))


def fill(r, rows, customers):
    out = list(SETUP)
    out.append("INSERT INTO o VALUES " + ", ".join(order(r, i, customers) for i in range(1, rows + 1)))
    out.append("INSERT INTO c VALUES " + ", ".join("(%d, 'cust %d', 'city %d', %d)" % (i, i, i % 20, i % 10 == 0) for i in range(customers)))
    out.append("INSERT INTO g VALUES " + ", ".join("(%d, 'label %d')" % (i, i % 13) for i in range(5, customers)))
    out.append("INSERT INTO p VALUES " + ", ".join("('cust %d', %s, %d)" % (
        r.randrange(customers), r.choice(["%d" % (i % 90), "'%d'" % (i % 90), "'x'", "NULL", "1.5"]), r.randrange(300)) for i in range(rows // 3)))
    out.append("INSERT INTO f (rowid, body, more) VALUES " + ", ".join("(%d, '%s', '%s')" % (i, words(r, r.randint(1, 14)), words(r, 3)) for i in range(1, rows // 3)))
    return out


def change(r, rows, customers, step):
    some = r.randint(1, rows)
    return r.choice([
        ["UPDATE o SET amount = amount + 1 WHERE cust = %d" % r.randrange(customers)],
        ["UPDATE o SET status = 'late' WHERE id = %d" % some, "UPDATE c SET vip = 1 - vip WHERE id < 5"],
        ["DELETE FROM o WHERE id = %d" % some, "DELETE FROM p WHERE rowid = %d" % r.randint(1, rows // 3)],
        ["INSERT INTO o VALUES " + ", ".join(order(r, rows + 100 * (step + 1) + j, customers) for j in range(20)),
         "INSERT INTO p VALUES ('cust 3', '7', 7)"],
        ["INSERT INTO f (body, more) VALUES ('%s', '%s')" % (words(r, 9), words(r, 2)), "DELETE FROM f WHERE rowid = %d" % r.randint(1, rows // 3),
         "UPDATE f SET body = '%s' WHERE rowid = %d" % (words(r, 7), r.randint(1, rows // 3))],
        ["UPDATE g SET label = 'new' WHERE no = %d" % r.randrange(customers), "INSERT INTO g VALUES (%d, 'again')" % r.choice([5, 1000 + step])],
        ["DELETE FROM g WHERE label = 'again'"],
        ["DELETE FROM f WHERE rowid BETWEEN %d AND %d" % (some // 3, some // 3 + rows // 30)],
        ["UPDATE p SET w = w + 1", "UPDATE c SET city = 'city x' WHERE id = %d" % r.randrange(customers), "UPDATE o SET day = '2026-06-15' WHERE id < 9"],
    ])


def queries(r, rows, customers):
    a, b = r.randrange(customers), r.randint(1, rows)
    day = "2026-%02d-%02d" % (r.randint(1, 12), r.randint(1, 28))
    out = [
        "SELECT count(*), sum(p.w) FROM c JOIN p ON p.k = c.name WHERE c.vip = 1",
        "SELECT count(*) FROM p a JOIN p b ON b.w = a.w AND b.k < a.k",
        f"SELECT count(*), sum(y.id) FROM o x JOIN o y ON y.cust = x.cust AND y.id > x.id AND y.amount < x.amount WHERE x.id < {b}",
        "SELECT count(*), sum(y.amount) FROM o x JOIN o y ON y.cust = x.cust AND y.day = x.day AND y.status = x.status",
        "SELECT count((SELECT y.amount FROM o y WHERE y.cust = x.cust AND y.day = x.day AND y.id = x.id + 1)) FROM o x",
        f"SELECT id, rank() OVER (PARTITION BY status ORDER BY amount DESC), sum(cust) OVER (ORDER BY day, id) FROM o ORDER BY id LIMIT {a % 5 + 1}",
        "SELECT c.id, (SELECT count(*) FROM p WHERE p.k = c.name) FROM c ORDER BY c.id LIMIT 30",
        "SELECT c.id, (SELECT max(w) FROM p WHERE p.v = c.id) FROM c ORDER BY c.id LIMIT 40",
        "SELECT count(*) FROM c WHERE EXISTS (SELECT 1 FROM o WHERE o.cust = c.id AND o.amount > 50)",
        "SELECT count(*) FROM c WHERE NOT EXISTS (SELECT 1 FROM p WHERE p.k = c.name)",
        "SELECT count(*) FROM o WHERE cust IN (SELECT id FROM c WHERE vip = 1)",
        "SELECT count(*) FROM p WHERE v IN (SELECT id FROM c)",
        f"SELECT count(*), sum(id) FROM o WHERE cust = {a}",
        f"SELECT id, amount FROM o WHERE cust > {a} AND cust < {a + 9} ORDER BY id LIMIT 10",
        f"SELECT count(*), sum(id) FROM o WHERE day >= '{day}' AND status = 'paid'",
        "SELECT count(*) FROM o WHERE status = 'open' AND amount > 20",
        "SELECT count(*) FROM o WHERE status IS NULL",
        "SELECT status, count(*), sum(id) FROM o GROUP BY status ORDER BY status",
        "SELECT day, count(*) FROM o GROUP BY day ORDER BY day LIMIT 5",
        "SELECT cust, count(*), min(id) FROM o GROUP BY cust ORDER BY cust DESC LIMIT 5",
        "SELECT DISTINCT day FROM o ORDER BY day LIMIT 6",
        "SELECT id, amount FROM o ORDER BY amount DESC, id LIMIT 7",
        f"SELECT id, note FROM o WHERE id > {b} AND status = 'open' ORDER BY id DESC LIMIT 5",
        "SELECT id, sum(cust) OVER (ORDER BY id) FROM o ORDER BY id LIMIT 5",
        "SELECT max(day), min(cust), max(id) FROM o",
        "SELECT c.city, count(*) FROM o JOIN c ON c.id = o.cust GROUP BY c.city ORDER BY c.city LIMIT 8",
        "SELECT c.city, sum(o.amount), count(*) FROM o JOIN c ON c.id = o.cust GROUP BY c.city ORDER BY 1 LIMIT 8",
        "SELECT c.vip, avg(o.amount), max(o.day) FROM o LEFT JOIN c ON c.id = o.cust GROUP BY 1 ORDER BY 1",
        f"SELECT count(*), sum(o.amount) FROM o JOIN c ON c.id = o.cust WHERE c.city = 'city {a % 20}'",
        "SELECT p.v % 3, total(o.amount) FROM o JOIN c ON c.id = o.cust JOIN p ON p.k = c.name GROUP BY 1 ORDER BY 1",
        f"SELECT o.id, c.name FROM o JOIN c ON c.id = o.cust WHERE o.id < {b} ORDER BY o.id DESC LIMIT 4",
        "SELECT cust FROM o EXCEPT SELECT id FROM c WHERE vip = 1 ORDER BY 1 LIMIT 9",
        f"SELECT note FROM o WHERE id = {b}",
        "SELECT count(DISTINCT note), count(DISTINCT cust) FROM o",
        "SELECT count(*) FROM o WHERE note LIKE '%7'",
        # (the values of expressions get copies, more of them than are kept: computed.c)
        f"SELECT count(*), sum(id) FROM o WHERE substr(day, 6, 2) = '{b % 12 + 1:02d}'",
        "SELECT substr(day, 1, 7), count(*), sum(id) FROM o GROUP BY 1 ORDER BY 1 LIMIT 12",
        "SELECT count(*) FROM o WHERE upper(status) = 'OPEN' AND length(note) > 5",
        f"SELECT count(*), max(length(note)) FROM o WHERE abs(cust - {a}) < 10",
        "SELECT CAST(amount / 10 AS INT), count(*) FROM o GROUP BY 1 ORDER BY 1",
        "SELECT sum(length(note)), sum(CASE WHEN status || 'x' = 'openx' THEN 1 ELSE 0 END) FROM o",
        "SELECT id FROM o ORDER BY round(amount) DESC, id LIMIT 6",
        f"SELECT count(*) FROM o WHERE replace(day, '-', '') > '{day.replace('-', '')}'",
        "SELECT hex(status), count(*) FROM o GROUP BY 1 ORDER BY 1",
        "SELECT (SELECT city FROM c WHERE id = o.cust) AS t, count(*), sum(o.id) FROM o GROUP BY t ORDER BY 1 LIMIT 9",
        "SELECT count(*) FROM o WHERE (SELECT vip FROM c WHERE id = o.cust) = 1 AND amount > 10",
        "SELECT (SELECT label FROM g WHERE no = o.cust) AS t, count(*), max(o.day) FROM o GROUP BY 1 ORDER BY 1 LIMIT 9",
        "SELECT g.label, count(*), sum(o.id) FROM o JOIN g ON g.no = o.cust GROUP BY 1 ORDER BY 1 DESC LIMIT 9",
        "SELECT o.id, c.city FROM o JOIN c ON c.id = o.cust ORDER BY c.city DESC, o.id LIMIT 6",
    ]
    r.shuffle(out)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--clients", type=int, default=6)
    ap.add_argument("--rounds", type=int, default=30)
    ap.add_argument("--rows", type=int, default=5000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    r = random.Random(a.seed)
    problems = []
    tmp = tempfile.mkdtemp(prefix="minidb-reads-")
    db = os.path.join(tmp, "s.db")
    err = open(os.path.join(tmp, "err"), "wb")
    env = dict(os.environ, TSAN_OPTIONS="halt_on_error=0 exitcode=66 history_size=4")
    srv = subprocess.Popen([os.path.abspath(a.bin), "serve", db], stdout=subprocess.PIPE, stderr=err, env=env)
    if not json.loads(srv.stdout.readline())["ok"]:
        sys.exit("the server did not start")
    lite = sqlite3.connect(":memory:", isolation_level=None)
    clients = [Client(db + ".sock") for _ in range(a.clients)]
    customers = 400
    for sql in fill(r, a.rows, customers):
        lite.execute(sql)
        if not clients[0].ask(sql)["ok"]:
            sys.exit(sql[:200])
    vec = lambda x: "[" + ", ".join("%.2f" % r.gauss(x % 5 == j, 0.6) for j in range(6)) + "]"
    for sql in VECTORS + ["INSERT INTO v VALUES " + ", ".join("(%d, %d, '%s')" % (i, i % 9, vec(i)) for i in range(1, 1500))]:
        clients[0].ask(sql)
    asked = 0
    for step in range(a.rounds):
        for sql in change(r, a.rows, customers, step):
            lite.execute(sql)
            got = clients[0].ask(sql)
            if not got["ok"]:
                problems.append("%s: %s" % (sql[:200], got))
        if r.random() < 0.5: clients[0].ask("UPDATE v SET e = '%s' WHERE id = %d" % (vec(1), r.randrange(1500)))
        # the same statement for every client at once, then the next one
        qs, ph = queries(r, a.rows, customers), phrases(r)
        nr = r.sample(near(r), 3)
        plain = [clients[1].ask(re.sub(r"\bD\b", f"max({D}, {D})", q)).get("rows") for q in nr]
        qs += [re.sub(r"\bD\b", D, q) for q in nr]
        gate = threading.Barrier(a.clients)
        answers = [[] for _ in clients]

        def run(k):
            try:
                for sql in qs:
                    gate.wait()
                    answers[k].append(clients[k].ask(sql))
                gate.wait()
                mine = list(range(len(ph)))
                random.Random(k).shuffle(mine)
                own = {i: clients[k].ask(ph[i]) for i in mine}
                answers[k] += [own[i] for i in range(len(ph))]
            except Exception as e:  # noqa: BLE001
                gate.abort()
                problems.append("client %d: %r" % (k, e))

        ts = [threading.Thread(target=run, args=(k,)) for k in range(a.clients)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        if problems:
            break
        for i, sql in enumerate(qs + ph):
            want = plain[i - len(qs) + len(nr)] if D in sql else [list(row) for row in lite.execute(sql)]
            for k in range(a.clients):
                asked += 1
                if answers[k][i].get("rows") != want:
                    problems.append("round %d, client %d: %s\n  %s\n  sqlite %s" % (step, k, sql, json.dumps(answers[k][i])[:300], str(want)[:300]))
    try:
        for c in clients:
            c.close()
    except OSError:
        pass
    srv.send_signal(signal.SIGTERM)
    rc = srv.wait(timeout=120)
    err.close()
    text = open(os.path.join(tmp, "err")).read()
    if rc != 0 or text:
        problems.append("server: exit code %s\n%s" % (rc, text[:20000]))
    print("%d answers, %d problems" % (asked, len(problems)))
    for p in problems[:3] + problems[3:][-1:]:
        print(p)
    if not problems:
        for f in os.listdir(tmp):
            os.unlink(os.path.join(tmp, f))
        os.rmdir(tmp)
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
