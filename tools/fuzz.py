#!/usr/bin/env python3
"""Fuzzer for minidb: feeds ./minidb-check randomly mutated SQL taken from
the public test files and saves every input that crashes it or makes the
sanitizers report an error. One run in five uses a database file in two
sessions (the second reopens what the first stored, branches included);
two in five keep a test file's statements in their order and change some.

  python3 tools/fuzz.py [SECONDS] [--seed N] [--bin ./minidb-check]

Crashing inputs go to fuzz-crashes/<hash>.sql (git-ignored). Fix the
cause, then turn the input into a regression test in unittests/.
"""
import glob
import hashlib
import os
import random
import subprocess
import sys
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(REPO, "minidb-check")
OUT = os.path.join(REPO, "fuzz-crashes")

TOKENS = ["(", ")", "'", '"', ";", ",", "*", "NULL", "SELECT", "FROM", "WHERE",
          "--", "/*", "*/", "x'", "X'0g'", "9223372036854775808", "-9223372036854775808",
          "1e999", "''", "CASE", "WHEN", "END", "IN", "BETWEEN", "AND", "LIKE",
          "GROUP BY", "ORDER BY", "LIMIT", "count(*)", "vector('[", "]')", "é", "\x00",
          "\\", "%", "_", "ESCAPE", "CAST(", " AS ", "DISTINCT", "HAVING", "VALUES",
          "embed('a b', 'potion')", "embed(NULL)", " GENERATED ALWAYS AS (", ") STORED",
          "minidb_models", "\u0130\u0301\u4e2d", "ORDER BY 1 LIMIT 3",
          "; CREATE BRANCH b; ", "; USE BRANCH b; ", "; USE BRANCH main; ", "; DROP BRANCH b; ",
          " FROM minidb_branches", "; BEGIN; ", "; ROLLBACK; "]


# Tables big enough for the access paths (column indexes need 64 rows,
# join lookups 16; an index is built when wanted twice), created before
# every batch, and query shapes that use them.
PRELUDE = """CREATE TABLE fa (id INTEGER PRIMARY KEY, g INTEGER, v REAL, s TEXT, b);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)
INSERT INTO fa SELECT i * 2, i % 17, (i % 40) / 3.0, 'w' || (i % 23),
  CASE i % 4 WHEN 0 THEN NULL WHEN 1 THEN i WHEN 2 THEN 'x' ELSE x'01' END FROM n;
CREATE TABLE fb (id INTEGER PRIMARY KEY, aid INTEGER, t TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400)
INSERT INTO fb SELECT i, i % 150, 't' || (i % 9) FROM n;
CREATE INDEX fa_g ON fa (g); CREATE INDEX fa_vs ON fa (v, s); CREATE INDEX fa_s ON fa (s);
CREATE INDEX fa_b ON fa (b); CREATE INDEX fb_aid ON fb (aid);
"""
ACCESS = ["SELECT id FROM fa WHERE g = 5", "SELECT id, v FROM fa WHERE v > 3 ORDER BY v, id LIMIT 5",
          "SELECT count(*), sum(g) FROM fa WHERE id BETWEEN 10 AND 90",
          "SELECT fa.id, fb.id FROM fa JOIN fb ON fb.aid = fa.id WHERE fa.id < 100",
          "SELECT fa.id FROM fb LEFT JOIN fa ON fa.id = fb.aid AND fa.g > 2",
          "SELECT * FROM fa, fb WHERE fb.id = fa.g AND fa.s = 'w3'", "SELECT s FROM fa ORDER BY s LIMIT 3 OFFSET 2",
          "SELECT b FROM fa WHERE b >= 'x' ORDER BY b", "SELECT id FROM fa WHERE 4.5 < v AND s = 'w1' ORDER BY v",
          "SELECT fa.g, count(*) FROM fa JOIN fb ON fb.id = fa.id JOIN fa AS f2 ON f2.g = fb.aid GROUP BY fa.g",
          "SELECT id FROM fa WHERE vec_distance_l2(vector('[1,2]'), '[1,2]') = 0 AND id = 4",
          "DELETE FROM fa WHERE id % 7 = 0", "UPDATE fa SET g = g + 1 WHERE s = 'w2'",
          "INSERT INTO fa (g, v, s) VALUES (5, 2.5, 'w3')", "INSERT OR REPLACE INTO fa (id, g) VALUES (8, 99)",
          "SELECT x.id, y.id FROM fa x JOIN fa y ON y.id BETWEEN x.id AND x.id + 5 WHERE x.s LIKE '%1%' AND x.g IN (3, 5, 7)",
          "SELECT x.g, count(*), sum(y.v) FROM fa x JOIN fa y ON y.v > x.v AND y.v < x.v + 0.5 GROUP BY x.g ORDER BY 2 DESC LIMIT 4",
          "SELECT count(*) FROM fa WHERE (g, id) IN (SELECT g, max(id) FROM fa GROUP BY g)",
          "SELECT g FROM fa UNION ALL SELECT aid FROM fb ORDER BY 1 DESC LIMIT 5", "SELECT (SELECT g FROM fa UNION SELECT aid FROM fb)",
          "SELECT fa.g, count(*) FROM fb LEFT JOIN fa ON fb.t = 't3' AND fa.id = fb.aid WHERE fa.b IS NULL OR fa.v > 2 GROUP BY fa.g",
          "SELECT x.n, fa.id FROM (SELECT aid AS n FROM fb GROUP BY aid LIMIT 5) x JOIN fa ON fa.g = x.n",
          "SELECT v, count(*) FROM fa WHERE length(s) = 2 GROUP BY v ORDER BY v LIMIT 3"]


def load_scripts():
    """The same files as whole scripts: each statement finds its tables."""
    scripts = []
    for path in glob.glob(os.path.join(REPO, "tests", "stage*", "*.test")):
        got = load_statements([path], [])
        if len(got) > 2:
            scripts.append(got)
    for path in glob.glob(os.path.join(REPO, "unittests", "sql", "*.sql")):
        if os.path.getsize(path) < 40000:
            scripts.append(load_statements([], [path]))
    return scripts


def script_batch(rng, script):
    """Up to 60 statements of one script in their order, some of them
    changed (and some run again after others)."""
    lo = 0 if len(script) <= 60 else rng.randrange(0, len(script) - 50)
    head = script[:10] if lo > 10 else []
    out = []
    for st in head + script[lo:lo + 60]:
        k = rng.random()
        out.append(mutate(rng, st, repeat=False) if k < 0.25 else st)
        if k > 0.92:
            out.append(rng.choice(script))
    return out


def load_statements(tests=None, files=None):
    stmts = []
    tests = glob.glob(os.path.join(REPO, "tests", "stage*", "*.test")) if tests is None else tests
    files = glob.glob(os.path.join(REPO, "unittests", "sql", "*.sql")) if files is None else files
    for path in tests:
        with open(path, encoding="utf-8", errors="replace") as f:
            block = []
            for line in f:
                line = line.rstrip("\n")
                if not line.strip():
                    if block:
                        sql = [l for l in block[1:] if not l.startswith("#")]
                        if "----" in sql:
                            sql = sql[:sql.index("----")]
                        if sql and block[0].split()[0] in ("statement", "query"):
                            stmts.append("\n".join(sql))
                    block = []
                else:
                    block.append(line)
    # regression files (incl. branches): one statement ends at a line ending in ';'
    for path in files:
        with open(path, encoding="utf-8", errors="replace") as f:
            cur = []
            for line in f:
                cur.append(line.rstrip("\n"))
                if line.rstrip().endswith(";"):
                    stmts.append("\n".join(cur))
                    cur = []
    return stmts


def mutate(rng, s, repeat=True):
    """repeat=False: no repeated substrings (on the big prelude tables a
    repeated "JOIN fa" is a cross join that legitimately never ends)."""
    for _ in range(rng.randint(1, 4)):
        op = rng.randrange(6)
        if op == 2 and not repeat:
            op = 1
        i = rng.randint(0, len(s))
        if op == 0 and s:
            j = min(len(s), i + rng.randint(1, 8))
            s = s[:i] + s[j:]
        elif op == 1:
            s = s[:i] + rng.choice(TOKENS) + s[i:]
        elif op == 2 and s:
            j = min(len(s), i + rng.randint(1, 20))
            s = s[:i] + s[i:j] * rng.randint(2, 50) + s[j:]
        elif op == 3:
            s = s[:i] + chr(rng.randint(1, 0x2FFF)) + s[i:]
        elif op == 4:
            n = rng.choice([10, 100, 2000])
            s = s[:i] + "(" * n + "1" + ")" * n + s[i:]
        else:
            s = s[:i] + "'" + "a" * rng.choice([1, 1000, 100000]) + "'" + s[i:]
    return s


def run_once(sql, path=None):
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1")
    try:
        p = subprocess.run([BIN, "--json"] + ([path] if path else []), input=sql.encode("utf-8", "surrogatepass"),
                           capture_output=True, timeout=30, env=env)
    except subprocess.TimeoutExpired:
        return "timeout"
    err = p.stderr.decode("utf-8", "replace")
    if p.returncode != 0 or "Sanitizer" in err or "runtime error" in err:
        return err[-2000:] or f"exit code {p.returncode}"
    return None


def main():
    global BIN
    if "--bin" in sys.argv:
        BIN = os.path.abspath(sys.argv[sys.argv.index("--bin") + 1])
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else 600
    seed = int(sys.argv[sys.argv.index("--seed") + 1]) if "--seed" in sys.argv else int(time.time())
    rng = random.Random(seed)
    stmts = load_statements()
    scripts = load_scripts()
    os.makedirs(OUT, exist_ok=True)
    end = time.time() + seconds
    runs = found = 0
    while time.time() < end:
        batch, prelude = [], PRELUDE
        if rng.random() < 0.4:
            batch, prelude = script_batch(rng, rng.choice(scripts)), ""
        while prelude and len(batch) < 40:
            if rng.random() < 0.5:
                batch.append(mutate(rng, rng.choice(stmts)))
            else:
                q = rng.choice(ACCESS)
                batch += [q, q] if rng.random() < 0.5 else [mutate(rng, q, repeat=False)]
        sql = prelude + ";\n".join(batch) + ";\n"
        if rng.random() < 0.2:
            # a database file, in two sessions (the second reopens it, with
            # the branches the first one stored)
            path = os.path.join(OUT, "fuzz-%d.db" % os.getpid())
            if os.path.exists(path):
                os.unlink(path)
            half = len(batch) // 2
            first = prelude + ";\n".join(batch[:half]) + ";\n"
            problem = run_once(first, path) or run_once(";\n".join(batch[half:]) + ";\n", path)
            if problem:
                problem = "file sessions (split after statement %d of the batch)\n%s" % (half, problem)
            if os.path.exists(path):
                os.unlink(path)
        else:
            problem = run_once(sql)
        runs += 1
        if problem:
            name = hashlib.sha1(sql.encode("utf-8", "surrogatepass")).hexdigest()[:12]
            with open(os.path.join(OUT, name + ".sql"), "w", encoding="utf-8", errors="surrogatepass") as f:
                f.write(sql)
            with open(os.path.join(OUT, name + ".txt"), "w") as f:
                f.write(problem)
            found += 1
            print(f"problem saved: fuzz-crashes/{name}.sql")
    print(f"fuzz: seed {seed}, {runs} runs of about 40 statements, {found} problem inputs")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
