#!/usr/bin/env python3
"""Fuzzer for minidb: feeds ./minidb-check randomly mutated SQL taken from
the public test files and saves every input that crashes it or makes the
sanitizers report an error.

  python3 tools/fuzz.py [SECONDS] [--seed N]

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
          "minidb_models", "\u0130\u0301\u4e2d", "ORDER BY 1 LIMIT 3"]


def load_statements():
    stmts = []
    for path in glob.glob(os.path.join(REPO, "tests", "stage*", "*.test")):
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
    return stmts


def mutate(rng, s):
    for _ in range(rng.randint(1, 4)):
        op = rng.randrange(6)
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


def run_once(sql):
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1")
    try:
        p = subprocess.run([BIN, "--json"], input=sql.encode("utf-8", "surrogatepass"),
                           capture_output=True, timeout=30, env=env)
    except subprocess.TimeoutExpired:
        return "timeout"
    err = p.stderr.decode("utf-8", "replace")
    if p.returncode != 0 or "Sanitizer" in err or "runtime error" in err:
        return err[-2000:] or f"exit code {p.returncode}"
    return None


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else 600
    seed = int(sys.argv[sys.argv.index("--seed") + 1]) if "--seed" in sys.argv else int(time.time())
    rng = random.Random(seed)
    stmts = load_statements()
    os.makedirs(OUT, exist_ok=True)
    end = time.time() + seconds
    runs = found = 0
    while time.time() < end:
        batch = [mutate(rng, rng.choice(stmts)) for _ in range(40)]
        sql = ";\n".join(batch) + ";\n"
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
    print(f"fuzz: seed {seed}, {runs} runs of 40 statements, {found} problem inputs")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
