#!/usr/bin/env python3
"""Many clients of ./minidb serve at once, each doing random work.

Clients run at full speed on their own connections: money transfers in
transactions, inserts, prepared lookups, GROUP BY, indexed ranges, vector
searches (with an index), keyword searches, embed(), schema changes,
branches, broken requests, sudden disconnects, and TEMP tables that all
clients call the same, with a TEMP trigger on a stored table. Checked: the sum of all
balances in every answer, rows a client inserted are there after its
commit, a TEMP table has what its client put there, answers inside a
transaction do not change, nobody gets an
unexpected error, PRAGMA integrity_check, and that the server ends with
code 0. With ./minidb-threads (./build.sh threads) every data race is
reported.

  tools/probe_server.py [--bin ./minidb] [--clients N] [--seconds S] [--seed N]
"""
import argparse
import json
import os
import random
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RETRY = ("database_busy", "write_conflict")
N = 200
DIMS = 16
problems = []


class Client:
    def __init__(self, sock):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(sock)
        self.f = self.s.makefile("rb")

    def raw(self, line):
        self.s.sendall(line + b"\n")
        got = self.f.readline()
        if not got:
            raise ConnectionError("the server closed the connection")
        return json.loads(got)

    def ask(self, sql, params=None):
        req = {"sql": sql}
        if params is not None:
            req["params"] = params
        return self.raw(json.dumps(req).encode())

    def close(self):
        self.f.close()
        self.s.close()


def code(got):
    return "ok" if got.get("ok") else got.get("error", {}).get("code")


def vec(r):
    return "[" + ",".join(f"{r.gauss(0, 1):.4f}" for _ in range(DIMS)) + "]"


def words(r, n):
    return " ".join(f"w{int(r.expovariate(0.05))}" for _ in range(n))


def work(sock, seed, until, models, counts):
    r = random.Random(seed)
    c = Client(sock)
    mine = 0

    def need(got, what, ok=()):
        if code(got) != "ok" and code(got) not in ok:
            problems.append(f"client {seed}: {what}: {json.dumps(got)[:300]}")
        return got.get("ok")

    def total(where, state="durable"):
        got = c.ask("SELECT sum(balance), count(*) FROM accounts")
        if need(got, where) and got["rows"] != [[1000 * N, N]]:
            problems.append(f"client {seed}: {where} ({state}): {got['rows']}")
        # (indexes with values of their own, xvals.c, follow the commits)
        x = r.randint(1, N)
        got = c.ask(f"SELECT a.id, b.id FROM accounts a JOIN accounts b ON b.name = 'ACC' || a.id WHERE a.name = 'aCC{x}'")
        if need(got, where) and got["rows"] != [[x, x]]:
            problems.append(f"client {seed}: {where} ({state}): name aCC{x}: {got['rows']}")
        got = c.ask("SELECT (SELECT count(*) FROM accounts WHERE balance % 10 = 3 AND balance > 500), (SELECT count(*) FROM accounts WHERE +balance % 10 = 3 AND +balance > 500)")
        if need(got, where) and got["rows"][0][0] != got["rows"][0][1]:
            problems.append(f"client {seed}: {where} ({state}): balance % 10: {got['rows']}")

    own = []  # the rows of TEMP TABLE mine, or empty: none made

    def temp_step():
        if not own:
            for sql in ("CREATE TEMP TABLE mine (x INTEGER PRIMARY KEY, y, v VECTOR(4))", "CREATE INDEX mine_y ON mine (y)",
                        "CREATE VECTOR INDEX mine_v ON mine (v) METRIC l2", "CREATE TEMP VIEW big AS SELECT * FROM mine WHERE y > 500",
                        "CREATE TEMP TRIGGER seen AFTER UPDATE ON accounts WHEN new.balance = old.balance BEGIN INSERT INTO mine (y) VALUES (new.id); END",
                        f"INSERT INTO mine (y, v) VALUES ({seed}, '[1,2,3,4]')"):
                need(c.ask(sql), sql)  # (never busy: nobody else is asked)
            own.append(seed)
        op = r.random()
        if op < 0.3:
            k = r.choice([1, 1, 3, 100])
            need(c.ask("INSERT INTO mine (y, v) VALUES " + ", ".join(f"({i}, '[{i},2,{seed},4]')" for i in range(k))), "TEMP insert")
            own.extend(range(k))
        elif op < 0.4:
            need(c.ask("DELETE FROM mine WHERE y = 0"), "TEMP delete")
            own[:] = [y for y in own if y != 0]
        elif op < 0.6:  # the trigger on what all share
            ids = sorted({r.randint(1, N), r.randint(1, N)})
            got = c.ask(f"UPDATE accounts SET balance = balance WHERE id IN ({', '.join(map(str, ids))})")
            if need(got, "TEMP trigger", RETRY):
                own.extend(ids)
        elif op < 0.8:  # rolled back
            need(c.ask("BEGIN"), "BEGIN")
            need(c.ask("INSERT INTO mine (y) SELECT id FROM accounts"), "TEMP insert")
            if r.random() < 0.5:
                need(c.ask("DROP TRIGGER seen"), "DROP TRIGGER")
            if r.random() < 0.3:
                need(c.ask("DROP TABLE mine"), "DROP TABLE")
            need(c.ask("ROLLBACK"), "ROLLBACK")
        elif op < 0.9:
            got = c.ask("SELECT count(*) FROM mine m JOIN accounts a ON a.id = m.y WHERE a.id <= 200")
            if need(got, "TEMP join") and got["rows"] != [[sum(1 <= y <= N for y in own)]]:
                problems.append(f"client {seed}: TEMP join {got['rows']}")
        elif len(own) > 1000:
            for sql in ("DROP VIEW big", "DROP TRIGGER seen", "DROP TABLE mine"):
                need(c.ask(sql), sql)
            own.clear()
            return
        got = c.ask("SELECT count(*), sum(y), (SELECT count(*) FROM big) FROM mine")
        if need(got, "TEMP table") and got["rows"] != [[len(own), sum(own), sum(y > 500 for y in own)]]:
            problems.append(f"client {seed}: TEMP table {got['rows']}, wanted {len(own)}, {sum(own)}")
        if r.random() < 0.2:
            got = c.ask("SELECT x FROM mine WHERE v IS NOT NULL ORDER BY vec_distance_l2(v, '[1,2,3,4]') LIMIT 1")
            if need(got, "TEMP vectors") and got["rows"] != [[1]]:
                problems.append(f"client {seed}: TEMP vectors {got['rows']}")

    try:
        need(c.raw(b'{"prepare": "acc", "sql": "SELECT balance FROM accounts WHERE id = ?"}'), "prepare")
        while time.monotonic() < until and len(problems) < 5:
            if r.random() < 0.15:
                temp_step()
            op = r.random()
            counts[0] += 1
            if op < 0.18:  # a transfer
                a, b, x = r.randint(1, N), r.randint(1, N), r.randint(1, 50)
                c.ask("BEGIN")
                for sql in (f"SELECT balance FROM accounts WHERE id = {a}",
                            f"UPDATE accounts SET balance = balance - {x} WHERE id = {a}",
                            f"UPDATE accounts SET balance = balance + {x} WHERE id = {b}",
                            "COMMIT" if r.random() < 0.9 else "ROLLBACK"):
                    got = c.ask(sql)
                    if not need(got, sql, RETRY):
                        need(c.ask("ROLLBACK"), "ROLLBACK")
                        break
            elif op < 0.33:  # own rows, each a commit
                got = c.ask("INSERT INTO log (client, n, body, v) VALUES (?, ?, ?, ?)", [seed, mine, words(r, 8), vec(r)])
                if need(got, "insert", RETRY):
                    mine += 1
            elif op < 0.40:
                got = c.ask(f"SELECT count(*) FROM log WHERE client = {seed}")
                if need(got, "own rows") and got["rows"] != [[mine]]:
                    problems.append(f"client {seed}: {got['rows']} rows of its own, inserted {mine}")
            elif op < 0.55:
                got = c.raw(b'{"run": "acc", "params": [%d]}' % r.randint(1, N))
                need(got, "lookup")
            elif op < 0.62:
                total("total")
            elif op < 0.68:  # a snapshot
                need(c.ask("BEGIN"), "BEGIN")
                q = r.choice(["SELECT count(*), max(id) FROM log", "SELECT client, count(*) FROM log GROUP BY client",
                              "SELECT sum(balance * id) FROM accounts"])
                one = c.ask(q)
                if r.random() < 0.3:
                    time.sleep(r.random() * 0.02)
                two = c.ask(q)
                if need(one, q) and need(two, q) and sorted(one["rows"]) != sorted(two["rows"]):
                    problems.append(f"client {seed}: {q} changed inside a transaction: {one['rows'][:5]} {two['rows'][:5]}")
                need(c.ask("COMMIT"), "COMMIT")
            elif op < 0.74:
                q = r.choice(["SELECT n % 7, count(*), sum(n), min(client) FROM log GROUP BY n % 7",
                              "SELECT id, n FROM log WHERE n BETWEEN 5 AND 9 ORDER BY n, id LIMIT 20",
                              "SELECT a.id, l.n FROM accounts a JOIN log l ON l.id = a.id WHERE a.balance > 990",
                              "SELECT count(*) FROM log WHERE n < 10 AND client = 3"])
                need(c.ask(q), q)
            elif op < 0.82:
                got = c.ask("SELECT id FROM log ORDER BY vec_distance_cosine(v, ?) LIMIT 5", [vec(r)])
                need(got, "vector search")
            elif op < 0.87:
                need(c.ask("INSERT INTO docs (body) VALUES (?)", [words(r, 12)]), "docs", RETRY)
            elif op < 0.92:
                need(c.ask("SELECT rowid, rank FROM docs WHERE docs MATCH ? ORDER BY rank LIMIT 5",
                           [f"w{r.randint(0, 30)} OR w{r.randint(0, 9)}*"]), "keyword search")
            elif op < 0.935 and models:
                need(c.ask("SELECT vec_distance_cosine(embed(?, 'potion'), embed('w1', 'potion'))", [words(r, 4)]), "embed")
            elif op < 0.95:  # schema changes
                t = f"tmp{seed}"
                for sql in (f"CREATE TABLE {t} (x INTEGER PRIMARY KEY, y)", f"INSERT INTO {t} (y) VALUES (1), (2), (3)",
                            f"CREATE INDEX {t}_y ON {t} (y)", f"SELECT count(*) FROM {t} WHERE y > 1",
                            f"DROP TABLE {t}"):
                    for _ in range(200):
                        if need(c.ask(sql), sql, RETRY):
                            break
            elif op < 0.965:  # a branch of its own
                b = f"b{seed}"
                for sql in (f"CREATE BRANCH {b}", f"USE BRANCH {b}", "UPDATE accounts SET balance = 0 WHERE id < 50",
                            "SELECT count(*) FROM accounts WHERE balance = 0", "USE BRANCH main", f"DROP BRANCH {b}"):
                    for _ in range(200):
                        got = c.ask(sql)
                        if need(got, sql, RETRY):
                            break
                    if sql.startswith("SELECT") and got.get("rows") and got["rows"][0][0] < 49:
                        problems.append(f"client {seed}: branch shows {got['rows']}")
                total("after a branch")
            elif op < 0.975:
                need(c.ask("SELECT count(*), sum(in_transaction) FROM minidb_sessions"), "sessions")
            elif op < 0.985:
                for bad in (b"{nonsense", b'{"sql": "SELEC"}', b'{"run": "nosuch"}', b"[]"):
                    if c.raw(bad).get("ok"):
                        problems.append(f"client {seed}: {bad} was accepted")
            else:  # gone in the middle of a transaction
                c.ask("BEGIN")
                c.ask("UPDATE accounts SET balance = balance + 1000 WHERE id = 1")
                if r.random() < 0.5:
                    c.s.sendall(b'{"sql": "SELECT * FROM log"}\n{"sql": "SEL')
                c.close()
                c = Client(sock)
                own.clear()
                need(c.raw(b'{"prepare": "acc", "sql": "SELECT balance FROM accounts WHERE id = ?"}'), "prepare")
        c.close()
    except Exception as e:  # noqa: BLE001
        problems.append(f"client {seed}: {type(e).__name__}: {e}")


def outsider(binary, db, until, counts):
    """Another process on the same file."""
    p = subprocess.Popen([binary, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    k = 0
    try:
        while time.monotonic() < until and len(problems) < 5:
            for sql in ("SELECT sum(balance), count(*) FROM accounts;",
                        f"INSERT INTO log (client, n) VALUES (-1, {k});",
                        "SELECT count(*) FROM log WHERE client = -1;"):
                p.stdin.write((sql + "\n").encode())
                p.stdin.flush()
                got = json.loads(p.stdout.readline())
                counts[1] += 1
                if sql.startswith("INSERT"):
                    k += got["ok"]
                if not got["ok"] and code(got) not in RETRY:
                    problems.append(f"outsider: {sql}: {got}")
                elif "sum" in sql and got["rows"] != [[1000 * N, N]]:
                    problems.append(f"outsider: totals {got['rows']}")
                elif sql.startswith("SELECT count") and got["rows"] != [[k]]:
                    problems.append(f"outsider: {got['rows']} rows, inserted {k}")
            time.sleep(0.005)
    except Exception as e:  # noqa: BLE001
        problems.append(f"outsider: {type(e).__name__}: {e}")
    p.stdin.close()
    if p.wait() != 0:
        problems.append(f"outsider: exit code {p.returncode}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--clients", type=int, default=8)
    ap.add_argument("--seconds", type=float, default=10)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--alone", action="store_true", help="no other process on the file")
    a = ap.parse_args()
    binary = os.path.abspath(a.bin)
    tmp = tempfile.mkdtemp(prefix="minidb-server-")
    db = os.path.join(tmp, "s.db")
    err = open(os.path.join(tmp, "err"), "wb")
    env = dict(os.environ, TSAN_OPTIONS="halt_on_error=0 exitcode=66 history_size=4")
    srv = subprocess.Popen([binary, "serve", db], stdout=subprocess.PIPE, stderr=err, env=env)
    if not json.loads(srv.stdout.readline())["ok"]:
        sys.exit("the server did not start")
    sock = db + ".sock"
    c = Client(sock)
    for sql in ("CREATE TABLE accounts (id INTEGER PRIMARY KEY, balance INTEGER NOT NULL, name TEXT COLLATE NOCASE UNIQUE)",
                "INSERT INTO accounts VALUES " + ", ".join(f"({i}, 1000, 'Acc{i}')" for i in range(1, N + 1)),
                "CREATE INDEX accounts_odd ON accounts (balance % 10, id) WHERE balance > 500",
                f"CREATE TABLE log (id INTEGER PRIMARY KEY, client INTEGER, n INTEGER, body TEXT, v VECTOR({DIMS}))",
                "CREATE INDEX log_n ON log (n)", "CREATE VECTOR INDEX log_v ON log (v) METRIC cosine",
                "CREATE VIRTUAL TABLE docs USING fts5(body)"):
        got = c.ask(sql)
        if not got["ok"]:
            sys.exit(f"{sql}: {got}")
    models = "potion" in json.dumps(c.ask("SELECT name FROM minidb_models"))
    until = time.monotonic() + a.seconds
    counts = [0, 0]
    ts = [threading.Thread(target=work, args=(sock, a.seed * 100 + i, until, models, counts)) for i in range(a.clients)]
    if not a.alone:
        ts.append(threading.Thread(target=outsider, args=(binary, db, until, counts)))
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    try:
        for q, want in (("PRAGMA integrity_check", [["ok"]]),
                        ("SELECT sum(balance), count(*) FROM accounts", [[1000 * N, N]]),
                        ("SELECT name FROM minidb_branches", [["main"]])):
            got = c.ask(q)
            if got.get("rows") != want:
                problems.append(f"{q} at the end: {json.dumps(got)[:300]}")
        c.close()
    except Exception as e:  # noqa: BLE001
        problems.append(f"at the end: {e}")
    srv.send_signal(signal.SIGTERM)
    try:
        rc = srv.wait(timeout=60)
    except subprocess.TimeoutExpired:
        srv.kill()
        rc = "none (killed after 60 s)"
    err.close()
    text = open(os.path.join(tmp, "err")).read()
    if rc != 0 or text:
        problems.append(f"server: exit code {rc}\n{text[:20000]}")
    print(f"{counts[0]} operations of {a.clients} clients, {counts[1]} of another process, {len(problems)} problems")
    for p in problems[:5] + problems[-1:]:
        print(p)
    if not problems:
        for f in os.listdir(tmp):
            os.unlink(os.path.join(tmp, f))
        os.rmdir(tmp)
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
