#!/usr/bin/env python3
"""--requests: the same work sent in different ways must give the same answers.

Random statements with parameters (lookups, ranges, inserts with "many",
upserts, updates, vector and keyword searches, wrong ones) go to one
process as prepared statements and as repeated texts (kept parsed,
prep.c; read without a JSON tree, requests.c), and to another one in
forms that take the plain way: every text different (a comment), strings
escaped, "many" as single statements in a savepoint. With --ref, a second
program (an older build) gets the first form too.

  tools/probe_requests.py [--bin ./minidb] [--ref OLD] [--rounds N] [--seed N]
"""
import argparse
import json
import os
import random
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SETUP = [
    "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, x REAL, n INTEGER)",
    "CREATE TABLE u (k TEXT UNIQUE, v INTEGER CHECK (v < 90), w TEXT DEFAULT 'd')",
    "CREATE TABLE vec (id INTEGER PRIMARY KEY, e VECTOR(4), tag TEXT)",
    "CREATE TABLE g (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER GENERATED ALWAYS AS (a * 2) STORED)",
    "CREATE INDEX t_n ON t (n)",
    "CREATE VIEW vw AS SELECT id, name FROM t WHERE n > 3",
    "CREATE VIRTUAL TABLE d USING fts5(body)",
]
# (statement, kinds of its parameters)
READS = [
    ("SELECT name FROM t WHERE id = ?", "i"),
    ("SELECT * FROM t WHERE ? = id", "i"),
    ("SELECT id, name AS nm, x FROM t WHERE t.id = ?", "i"),
    ("SELECT ID, NAME FROM t AS q WHERE q.id = ?", "i"),
    ("SELECT name FROM t WHERE rowid = ?", "i"),
    ("SELECT rowid, k FROM u WHERE rowid = ?", "i"),
    ("SELECT k, w FROM u WHERE rowid = ?", "i"),
    ("SELECT nope FROM t WHERE id = ?", "i"),
    ("SELECT name FROM t WHERE id = ? AND n > ?", "ii"),
    ("SELECT name FROM vw WHERE id = ?", "i"),
    ("SELECT body FROM d WHERE rowid = ?", "i"),
    ("SELECT id FROM t WHERE n = ? ORDER BY id LIMIT ?", "ii"),
    ("SELECT id FROM t WHERE n BETWEEN ? AND ? ORDER BY x, id", "ii"),
    ("SELECT ? + 1, ?2 || 'z', ?1", "ii"),
    ("SELECT count(*), sum(x) FROM t WHERE name LIKE ?", "s"),
    ("SELECT id FROM t WHERE id IN (?, ?, ?)", "iii"),
    ("SELECT id FROM vec ORDER BY vec_distance_cosine(e, ?) LIMIT 3", "v"),
    ("SELECT id, tag FROM vec WHERE tag = ? ORDER BY vec_distance_l2(e, ?) LIMIT 2", "sv"),
    ("SELECT rowid FROM d WHERE d MATCH ? ORDER BY rank LIMIT 3", "s"),
    ("SELECT name, (SELECT max(v) FROM u WHERE v < ?) FROM t WHERE id = ?", "ii"),
    ("SELECT 1 WHERE ? AND 0", "i"),
    ("SELECT -?", "i"),
    ("SELECT id FROM t ORDER BY ? LIMIT 2", "i"),
    ("SELECT * FROM g WHERE id = ?", "i"),
    ("WITH q AS (SELECT id FROM t WHERE n < ?) SELECT count(*) FROM q", "i"),
]
WRITES = [
    ("INSERT INTO t VALUES (?, ?, ?, ?)", "isri"),
    ("INSERT INTO t (name, n) VALUES (?, ?)", "si"),
    ("INSERT OR REPLACE INTO t VALUES (?, ?, ?, ?)", "isri"),
    ("INSERT OR IGNORE INTO u (k, v) VALUES (?, ?)", "si"),
    ("INSERT INTO u (k, v) VALUES (?, ?)", "si"),
    ("INSERT INTO u (k, v) VALUES (?, ?) ON CONFLICT (k) DO UPDATE SET v = excluded.v", "si"),
    ("INSERT INTO u (k, v, w) VALUES (lower(?), abs(?) + 1, 'x')", "si"),
    ("INSERT INTO vec VALUES (?, ?, ?)", "ivs"),
    ("INSERT INTO vec (e, tag) VALUES (?, upper(?))", "vs"),
    ("INSERT INTO g (id, a) VALUES (?, ?)", "ii"),
    ("INSERT INTO d VALUES (?)", "s"),
    ("INSERT INTO t (id, name) VALUES (?, ?) RETURNING id, name", "is"),
    ("INSERT OR FAIL INTO t (id, name) VALUES (?, ?)", "is"),
    ("UPDATE t SET name = ?, x = x + ? WHERE id = ?", "sri"),
    ("DELETE FROM t WHERE id = ?", "i"),
    ("INSERT INTO t (id) SELECT ? + 1000", "i"),
]
NAMED = [
    ("SELECT name FROM t WHERE id = :id", ("id",), "i"),
    ("SELECT :a, @b, $c, :a + 1", ("a", "b", "c"), "isr"),
    ("INSERT INTO t (id, name, n) VALUES (:id, :name, $n)", ("id", "name", "n"), "isi"),
    ("INSERT INTO t (id, name, n) VALUES (:id, :id || :name, ?3)", ("id", "name", "n"), "isi"),
    ("UPDATE t SET n = :n WHERE id = :id OR n = :n", ("n", "id"), "ii"),
]
OTHER = ["BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT a", "RELEASE a", "ROLLBACK TO a",
         "SELECT count(*), total(id) FROM t", "SELECT * FROM u ORDER BY rowid", "SELECT id, tag FROM vec ORDER BY id",
         "ALTER TABLE t RENAME COLUMN x TO x", "SELECT name FROM t WHERE id = 3", "SELECT name FROM t WHERE id = 3.0",
         "SELECT name FROM t WHERE id = '3'", "SELECT name FROM t WHERE id = NULL"]


def value(r, kind):
    if r.random() < 0.04:
        kind = r.choice("isrvn")
    if kind == "i":
        return r.choice([r.randint(1, 40), r.randint(1, 40), r.randint(1, 40), r.randint(-5, 100), 10**15, -2**63, 2**63])
    if kind == "s":
        return r.choice(["red", "blue", "Green apple", "a%", "x" * r.randint(0, 30), "é ü", "q\"uote\\", "3", "apple pie", "\u4e2d"])
    if kind == "r":
        return r.choice([1.5, -2.25e3, 1e-7, 0.1, 3.0, 1e300, r.random()])
    if kind == "v":
        n = 4 if r.random() < 0.97 else 3
        return {"vector": [r.choice([round(r.gauss(0, 1), 4), 1, 0, -2]) for _ in range(n)]}
    return r.choice([None, True, False, {"blob": "00ff"}])


def make(r, steps):
    """[(sql, params | None, many | None)]"""
    out = [(s, None, None) for s in SETUP]
    out.append(("INSERT INTO t VALUES (?, ?, ?, ?)", None, [[i, f"n{i}", i / 4, i % 7] for i in range(1, 31)]))
    out.append(("INSERT INTO vec VALUES (?, ?, ?)", None,
                [[i, {"vector": [r.gauss(0, 1) for _ in range(4)]}, r.choice(["red", "blue"])] for i in range(1, 31)]))
    for _ in range(steps):
        x = r.random()
        if x < 0.15:
            out.append((r.choice(OTHER), None, None))
            continue
        if x > 0.93:
            sql, names, kinds = r.choice(NAMED)
            obj = lambda: {(":" if r.random() < 0.2 else "") + n: value(r, k) for n, k in zip(names, kinds) if r.random() < 0.97}
            if sql[0] == "I" and r.random() < 0.5:
                out.append((sql, None, [obj() for _ in range(r.randint(0, 5))]))
            else:
                out.append((sql, obj(), None))
            continue
        sql, kinds = r.choice(READS if x < 0.6 else WRITES)
        if r.random() < 0.02:
            kinds = kinds[:-1]
        if x >= 0.6 and r.random() < 0.4:
            out.append((sql, None, [[value(r, k) for k in kinds] for _ in range(r.randint(0, 6))]))
        else:
            out.append((sql, [value(r, k) for k in kinds], None))
    out += [(s, None, None) for s in OTHER[6:9]]
    return out


def fast_form(r, work, ref):
    """Requests as drivers send them; how many answer lines each gives."""
    lines, names = [], {}
    skip = set()
    for sql, params, many in work:
        req = {}
        if (params is not None or many is not None) and r.random() < 0.5:
            # (before 2026-12-21 a LIMIT ? could not be prepared)
            if sql not in names and "nope" not in sql and not (ref and "LIMIT ?" in sql):
                names[sql] = f"p{len(names)}"
                skip.add(len(lines))
                lines.append(json.dumps({"prepare": names[sql], "sql": sql}))
        if sql in names and r.random() < 0.7:
            req["run"] = names[sql]
        else:
            req["sql"] = sql
        if params is not None:
            req["params"] = params
        if many is not None:
            req["many"] = many
        lines.append(json.dumps(req, separators=r.choice([(",", ":"), (", ", ": ")]), ensure_ascii=r.random() < 0.5))
    return lines, skip


def plain_form(work):
    lines = []
    for i, (sql, params, many) in enumerate(work):
        req = {"sql": f"{sql} /*{i}*/"}
        if params is not None:
            req["params"] = params
        if many is not None:
            req["many"] = many[:1] if len(many) == 1 else many
        text = json.dumps(req)
        lines.append(text.replace('"sql": "', '"sql": "\\u0020'))
    return lines


def run(binary, lines):
    p = subprocess.run([binary, "--requests"], input=("\n".join(lines) + "\n").encode(), stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE)
    out = p.stdout.decode(errors="replace").split("\n")[:-1]
    if p.returncode or len(out) != len(lines):
        print(f"exit code {p.returncode}, {len(out)} answers for {len(lines)} requests: {p.stderr.decode()[-500:]}")
        return None
    return out


def shape(line):
    a = json.loads(line)
    if "error" in a:
        del a["error"]["column"]  # (the plain form's texts start one column later)
    return a


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--ref")
    ap.add_argument("--rounds", type=int, default=40)
    ap.add_argument("--steps", type=int, default=250)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    bad = total = failed = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        work = make(r, a.steps)
        lines, skip = fast_form(r, work, a.ref)
        fast = run(a.bin, lines)
        plain = run(a.bin, plain_form(work))
        if fast is None or plain is None:
            print(f"seed {seed}")
            return 1
        if a.ref:
            ref = run(a.ref, lines)
            for i, (x, y) in enumerate(zip(fast, ref or [])):
                if x != y:
                    print(f"seed {seed}: {lines[i][:200]}\n  now {x[:300]}\n  ref {y[:300]}")
                    bad += 1
                    break
        got = [x for i, x in enumerate(fast) if i not in skip]
        for (sql, params, many), x, y in zip(work, got, plain):
            total += 1
            failed += '"ok": false' in x[:12]
            if shape(x) != shape(y):
                print(f"seed {seed}: {sql} {str(params if many is None else many)[:200]}\n  fast  {x[:300]}\n  plain {y[:300]}")
                bad += 1
                break
    print(f"{total} requests ({failed} answered with an error), {bad} differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
