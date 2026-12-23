#!/usr/bin/env python3
"""Area statements: random scripts in which bursts of SELECTs wait together between writes, so
that two reader sessions meet everything a SELECT builds on first use at the same moment (column
indexes, column copies, the keyword index, int8 copies and vector index data, recent embed()
results), and so that every kind of barrier is crossed (writes, transactions, PRAGMA
vector_recall, branches, statements given back). Each script runs with MINIDB_STATEMENTS=serial
and =parallel, =ahead or =batched in turn (MINIDB_STATEMENTS_MIN_US=0, MINIDB_STATEMENTS_AHEAD_MIN=0), in memory and
on a file; the outputs must be equal.

    python3 tools/statements_stress.py [--seeds 20] [--first 1] [--bin ./minidb] [--no-embed] [--size 3000]

With --bin ./minidb-threads or ./minidb-check a report on standard error fails the script."""
import argparse, os, random, re, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
WORDS = ("invoice delivery window garden station courier payment address ticket bridge refund price label "
         "tower ocean forest kitchen warehouse seat door lamp train bank order parcel branch store").split()


def vec(r, d=16):
    return "[" + ",".join("%.4f" % r.uniform(-1, 1) for _ in range(d)) + "]"


def script(seed, size, embed):
    r = random.Random(seed)
    s = []
    s.append("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT, d REAL);")
    s.append("CREATE INDEX t_a ON t (a);")
    s.append("CREATE INDEX t_c ON t (c);")
    s.append("CREATE TABLE u (k INTEGER PRIMARY KEY, a INTEGER, name TEXT);")
    s.append("CREATE VIRTUAL TABLE notes USING fts5(title, body);")
    s.append("CREATE TABLE v (id INTEGER PRIMARY KEY, cat INTEGER, emb VECTOR(16));")
    s.append("CREATE VIEW big_a AS SELECT a, count(*) AS n, sum(b) AS sb FROM t GROUP BY a;")
    s.append(f"WITH RECURSIVE g(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM g WHERE x < {size}) "
             "INSERT INTO t SELECT x, x % 97, (x * 7919) % 1000, 'w' || (x % 211), x / 7.0 FROM g;")
    s.append("WITH RECURSIVE g(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM g WHERE x < 97) "
             "INSERT INTO u SELECT x, x % 97, 'name' || x FROM g;")
    for i in range(0, 300, 50):
        rows = ", ".join("('%s', '%s')" % (" ".join(r.choice(WORDS) for _ in range(3)),
                                            " ".join(r.choice(WORDS) for _ in range(12))) for _ in range(50))
        s.append(f"INSERT INTO notes (title, body) VALUES {rows};")
    nv = max(200, size // 3)
    for i in range(0, nv, 100):
        rows = ", ".join(f"({i + j + 1}, {(i + j) % 10}, '{vec(r)}')" for j in range(100))
        s.append(f"INSERT INTO v (id, cat, emb) VALUES {rows};")

    def select():
        k = r.randrange(26 if embed else 24)
        a, b, w = r.randrange(97), r.randrange(1000), r.choice(WORDS)
        if k == 0: return f"SELECT count(*), sum(b), min(d), max(c) FROM t WHERE a = {a};"
        if k == 1: return f"SELECT id, b FROM t WHERE a = {a} AND b < {b} ORDER BY id LIMIT 5;"
        if k == 2: return f"SELECT c, count(*) FROM t WHERE c = 'w{a}' GROUP BY c;"
        if k == 3: return f"SELECT t.id, u.name FROM t JOIN u ON u.a = t.a WHERE t.id BETWEEN {b} AND {b + 3} ORDER BY t.id, u.k;"
        if k == 4: return f"SELECT a, count(*), avg(b) FROM t GROUP BY a ORDER BY a LIMIT 4 OFFSET {a % 90};"
        if k == 5: return f"SELECT rowid, title FROM notes WHERE notes MATCH '{w}' ORDER BY rank LIMIT 4;"
        if k == 6: return f"SELECT count(*) FROM notes WHERE notes MATCH '{w} OR {r.choice(WORDS)}';"
        if k == 7: return f"SELECT id FROM v ORDER BY vec_distance_cosine(emb, '{vec(r)}') LIMIT 5;"
        if k == 8: return f"SELECT id FROM v WHERE cat = {a % 10} ORDER BY vec_distance_cosine(emb, '{vec(r)}') LIMIT 5;"
        if k == 9: return f"SELECT id FROM v WHERE cat < {a % 10 + 1} ORDER BY vec_distance_l2(emb, '{vec(r)}') LIMIT 3;"
        if k == 10: return f"SELECT n, sb FROM big_a WHERE a = {a};"
        if k == 11: return f"SELECT id, sum(b) OVER (PARTITION BY a ORDER BY id) FROM t WHERE id < {b % 60 + 2} ORDER BY id;"
        if k == 12: return f"WITH x AS (SELECT a, max(b) AS m FROM t GROUP BY a) SELECT count(*) FROM x WHERE m > {b};"
        if k == 13: return f"SELECT (SELECT count(*) FROM t WHERE t.a = u.a) FROM u WHERE k = {a + 1};"
        if k == 14: return f"SELECT changes(), total_changes(), last_insert_rowid();"
        if k == 15: return f"SELECT name FROM minidb_schema ORDER BY name LIMIT 3;"
        if k == 16: return f"SELECT name FROM minidb_branches ORDER BY name;"
        if k == 17: return f"SELECT value FROM json_each('[{a}, {b}, \"{w}\"]');"
        if k == 18: return f"SELECT nosuch FROM t WHERE id = {a};"
        if k == 19: return f"SELECT * FROM missing_{a};"
        if k == 20: return f"SELECT id, c FROM t WHERE c >= 'w{a}' ORDER BY c, id LIMIT 3;"
        if k == 21: return f"SELECT max(id), count(DISTINCT a) FROM t WHERE b BETWEEN {b} AND {b + 40};"
        if k == 22: return f"SELECT EXISTS (SELECT 1 FROM t WHERE a = {a} AND b = {b}), (SELECT min(id) FROM t WHERE c = 'w{a}');"
        if k == 23: return f"VALUES ({a}, '{w}'), ({b}, NULL);"
        if k == 24: return f"SELECT vec_dims(embed('{w} {r.choice(WORDS)}'));"
        return f"SELECT id FROM v ORDER BY vec_distance_cosine(emb, vec_slice(embed('{w}'), 0, 16)) LIMIT 2;" if False \
            else f"SELECT round(vec_distance_cosine(embed('{w}'), embed('{r.choice(WORDS)} {w}')), 3);"

    def write():
        k = r.randrange(18)
        a, b, w = r.randrange(97), r.randrange(1000), r.choice(WORDS)
        if k >= 16:  # single changes one after the other (on a file their commits are grouped: area commits)
            return [r.choice([f"INSERT INTO t (a, b, c, d) VALUES ({r.randrange(97)}, {r.randrange(1000)}, 'w{a}', 0.5);",
                              f"UPDATE t SET b = b + 1 WHERE id = {r.randrange(1, 3000)};",
                              f"DELETE FROM t WHERE id = {r.randrange(1, 3000)};",
                              f"INSERT INTO u VALUES ({a + 1}, 1, 'dup');",
                              f"UPDATE u SET a = a + 1 WHERE k = {r.randrange(1, 98)};"]) for _ in range(r.randrange(2, 14))]
        if k == 0: return [f"INSERT INTO t (a, b, c, d) VALUES ({a}, {b}, 'w{a}', {b / 3.0});"]
        if k == 1: return [f"UPDATE t SET b = b + 1 WHERE a = {a};"]
        if k == 2: return [f"DELETE FROM t WHERE id = {b + 1};"]
        if k == 3: return [f"INSERT INTO notes (title, body) VALUES ('{w}', '{w} {r.choice(WORDS)} {r.choice(WORDS)}');"]
        if k == 4: return [f"INSERT INTO v (cat, emb) VALUES ({a % 10}, '{vec(r)}');"]
        if k == 5: return [f"DELETE FROM v WHERE id = {b % 300 + 1};"]
        if k == 6: return ["BEGIN;", f"UPDATE t SET d = d + 1 WHERE a = {a};", select(), select(), "COMMIT;"]
        if k == 7: return ["BEGIN;", f"DELETE FROM t WHERE a = {a};", select(), "ROLLBACK;"]
        if k == 8: return [f"PRAGMA vector_recall = {r.choice(['0.95', '0.99', '1.0', '0.8'])};"]
        if k == 9: return ["CREATE VECTOR INDEX IF NOT EXISTS v_emb ON v (emb) METRIC cosine;"]
        if k == 10: return [f"WITH s(x) AS (SELECT {b}) INSERT INTO t (a, b, c, d) SELECT {a}, x, 'w{a}', 1.5 FROM s;"]
        if k == 11: return [f"CREATE TEMP TABLE IF NOT EXISTS tmp{a % 3} (x INTEGER);", f"INSERT INTO tmp{a % 3} VALUES ({b});",
                            f"SELECT count(*) FROM tmp{a % 3};", f"SELECT sum(x) FROM temp.tmp{a % 3};"]
        if k == 12: return [f"CREATE BRANCH IF NOT EXISTS br{a % 2};", f"USE BRANCH br{a % 2};", select(), select(),
                            f"UPDATE t SET b = 0 WHERE id = {b + 1};", select(), "USE BRANCH main;"]
        if k == 13: return [f"DROP INDEX IF EXISTS t_extra;", f"CREATE INDEX t_extra ON t (b);"]
        if k == 14: return [f"UPDATE u SET name = name || 'x' WHERE k = {a + 1};"]
        return [f"INSERT OR REPLACE INTO u VALUES ({a + 1}, {b % 97}, 'again{b}');"]

    for _ in range(60):
        s.extend(select() for _ in range(r.choice([1, 2, 2, 3, 5, 8, 12, 40])))
        s.extend(write())
    s.extend(select() for _ in range(20))
    return s


def run(binary, text, mode, dbpath):
    env = dict(os.environ, MINIDB_STATEMENTS=mode, MINIDB_STATEMENTS_MIN_US="0", MINIDB_STATEMENTS_AHEAD_MIN="0",
               MINIDB_STATEMENTS_TRACE="1")
    p = subprocess.run([binary, "--json"] + ([dbpath] if dbpath else []), input=text.encode(), capture_output=True,
                       env=env, timeout=1800)
    err = p.stderr.decode("utf-8", "replace")
    m = re.search(r"statements parallel: (\d+) runs, (\d+) statements in them, (\d+) given back", err)
    rest = "\n".join(ln for ln in err.split("\n") if ln and "statements parallel:" not in ln and "statements ahead:" not in ln and "statements batched:" not in ln)
    return p.stdout.decode("utf-8", "replace").split("\n"), p.returncode, rest, [int(x) for x in m.groups()] if m else [0, 0, 0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seeds", type=int, default=20)
    ap.add_argument("--first", type=int, default=1)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--no-embed", action="store_true")
    ap.add_argument("--size", type=int, default=3000)
    ap.add_argument("--keep", help="write the first script that differs here")
    ap.add_argument("--modes", default="parallel,ahead,batched", help="the methods compared with serial, in turn by seed")
    args = ap.parse_args()
    bad, total, lines = 0, [0, 0, 0], 0
    for seed in range(args.first, args.first + args.seeds):
        stmts = script(seed, args.size, not args.no_embed)
        text = "\n".join(stmts) + "\n"
        modes = [m for m in args.modes.split(",") if m]
        mode = modes[seed % len(modes)]
        for where in ("memory", "file"):
            with tempfile.TemporaryDirectory() as d:
                a, rc_a, err_a, _ = run(args.bin, text, "serial", os.path.join(d, "a.db") if where == "file" else None)
                b, rc_b, err_b, st = run(args.bin, text, mode, os.path.join(d, "b.db") if where == "file" else None)
            total = [x + y for x, y in zip(total, st)]
            problem = None
            if rc_a != 0 or rc_b != 0 or err_a or err_b:
                problem = f"exit status {rc_a}/{rc_b}; standard error serial: {err_a[:1500]} {mode}: {err_b[:3000]}"
            elif len(a) != len(b) or len(a) != len(stmts) + 1:
                problem = f"{len(stmts)} statements, {len(a) - 1} lines serial, {len(b) - 1} {mode}"
            else:
                for i, (x, y) in enumerate(zip(a, b)):
                    lines += 1
                    if x != y:
                        problem = f"statement {i + 1}: {stmts[i][:300]}\n    serial:   {x[:400]}\n    {mode}: {y[:400]}"
                        break
            if problem:
                bad += 1
                print(f"DIFF seed {seed} ({where}, {mode}): {problem}")
                if args.keep:
                    with open(args.keep, "w") as f:
                        f.write(text)
                break
    print(f"{args.seeds} seeds, {lines} lines compared, {bad} differ; parallel: {total[0]} runs, "
          f"{total[1]} statements in them, {total[2]} given back")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
