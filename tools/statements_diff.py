#!/usr/bin/env python3
"""Area statements: the method parallel must print what serial prints. Every public test file's SQL
and every script in unittests/sql is sent as one script (so its SELECTs wait together) to ./minidb --json twice, MINIDB_STATEMENTS=serial
and =parallel, then serial and =ahead, then serial and =batched, with MINIDB_STATEMENTS_MIN_US=0 (every pair of waiting SELECTs starts a run)
and MINIDB_STATEMENTS_AHEAD_MIN=0 (every waiting statement is parsed ahead), in memory
and on a new database file, and the outputs are compared line by line.

    python3 tools/statements_diff.py [--bin ./minidb] [--file-only|--memory-only] [--repeat N] [FILES…]

--bin ./minidb-threads (./build.sh threads) or ./minidb-check: a report on standard error or a
nonzero exit status fails the file. Lines of statements whose answer may differ between two runs
(random(), the clock) are not compared. Prints how many runs were made and how many statements
were given back."""
import argparse, glob, os, re, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
UNSTABLE = re.compile(r"random|'now'|current_time|current_date|current_timestamp|julianday\(\)|unixepoch\(\)|"
                      r"datetime\(\)|date\(\)|time\(\)|strftime\('[^']*'\)|minidb_sessions", re.I)


def statements(path):
    """The SQL of a test file's statement and query blocks (other blocks and protocols left out)."""
    out, requests = [], False
    d = os.path.dirname(os.path.abspath(path))
    with open(path, encoding="utf-8") as f:
        blocks = re.split(r"\n\s*\n", f.read())
    for b in blocks:
        lines = [ln for ln in b.split("\n") if not ln.startswith("#")]
        while lines and not lines[0].strip():
            lines.pop(0)
        if not lines:
            continue
        head = lines[0].split()
        if head[0] == "protocol":
            requests = len(head) > 1 and head[1] == "requests"
            continue
        if head[0] in ("session", "connect", "server"):
            return None  # one statement at a time: nothing waits
        if head[0] not in ("statement", "query") or requests:
            continue
        body = []
        for ln in lines[1:]:
            if ln.strip() == "----":
                break
            body.append(ln)
        sql = "\n".join(body).replace("{dir}", d).strip()
        if sql:
            out.append(sql if sql.endswith(";") else sql + ";")
    return out


def run(binary, script, mode, dbpath):
    env = dict(os.environ, MINIDB_STATEMENTS=mode, MINIDB_STATEMENTS_MIN_US="0", MINIDB_STATEMENTS_AHEAD_MIN="0",
               MINIDB_STATEMENTS_TRACE="1")
    p = subprocess.run([binary, "--json"] + ([dbpath] if dbpath else []), input=script.encode("utf-8"),
                       capture_output=True, env=env, timeout=600)
    err = p.stderr.decode("utf-8", "replace")
    m = re.search(r"statements parallel: (\d+) runs, (\d+) statements in them, (\d+) given back", err)
    rest = "\n".join(ln for ln in err.split("\n") if ln and "statements parallel:" not in ln and "statements ahead:" not in ln and "statements batched:" not in ln)
    return p.stdout.decode("utf-8", "replace").split("\n"), p.returncode, rest, [int(x) for x in m.groups()] if m else [0, 0, 0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--file-only", action="store_true")
    ap.add_argument("--memory-only", action="store_true")
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--modes", default="parallel,ahead,batched", help="the methods compared with serial")
    ap.add_argument("files", nargs="*")
    args = ap.parse_args()
    files = args.files or (sorted(glob.glob(os.path.join(ROOT, "tests", "stage*", "*.test"))) +
                           sorted(glob.glob(os.path.join(ROOT, "unittests", "sql", "*.sql"))))
    bad = 0
    total = [0, 0, 0]
    checked = lines = 0
    for path in files:
        if path.endswith(".sql"):  # a plain script (unittests/sql): its lines are not told apart
            with open(path, encoding="utf-8") as f:
                script = f.read()
            stmts = [script] * (script.count("\n") + 2)
        else:
            stmts = statements(path)
            if not stmts:
                continue
            script = "\n".join(stmts) + "\n"
        for where in ("memory", "file"):
            if (where == "file" and args.memory_only) or (where == "memory" and args.file_only):
                continue
            for mode in [m for m in args.modes.split(",") if m] * args.repeat:
                with tempfile.TemporaryDirectory() as d:
                    a, rc_a, err_a, _ = run(args.bin, script, "serial", os.path.join(d, "a.db") if where == "file" else None)
                    b, rc_b, err_b, st = run(args.bin, script, mode, os.path.join(d, "b.db") if where == "file" else None)
                total = [x + y for x, y in zip(total, st)]
                checked += 1
                problem = None
                if rc_b != 0 or err_b != err_a:
                    problem = f"exit status {rc_b}, standard error: {err_b[:2000]}"
                elif len(a) != len(b):
                    problem = f"{len(a)} lines serial, {len(b)} {mode}"
                else:
                    for i, (x, y) in enumerate(zip(a, b)):
                        lines += 1
                        if x != y and not (i < len(stmts) and UNSTABLE.search(stmts[i])):
                            problem = (f"statement {i + 1}: {stmts[i][:300] if i < len(stmts) else '?'}\n"
                                       f"    serial:   {x[:400]}\n    {mode}: {y[:400]}")
                            break
                if problem:
                    bad += 1
                    print(f"DIFF {os.path.relpath(path, ROOT)} ({where}, {mode}): {problem}")
                    break
    print(f"{checked} scripts, {lines} lines compared, {bad} differ; parallel: {total[0]} runs, "
          f"{total[1]} statements in them, {total[2]} given back")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
