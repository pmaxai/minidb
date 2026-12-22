#!/usr/bin/env python3
"""Area statements, method ahead: loads of long and short statements, written to the program in pieces of
random sizes (so that sometimes several whole statements wait in its input and sometimes half of one).
INSERTs of 1 to 3000 literal rows whose texts hold quotes, semicolons and comment marks, statements with a
syntax error at their start, middle or end, constraint errors, UPDATEs, DELETEs, long SELECTs, transactions
and comments between statements. Each script runs with MINIDB_STATEMENTS=serial, =ahead, and =ahead with
MINIDB_STATEMENTS_AHEAD_MIN=0 and MINIDB_STATEMENTS_MIN_US=0 (every waiting statement parsed ahead, every
pair of SELECTs a run), in memory and on a file; the answers must be equal line by line.

    python3 tools/statements_ahead.py [--seeds 10] [--first 1] [--size 150] [--bin ./minidb] [--keep FILE]"""
import argparse, os, random, re, subprocess, sys, tempfile, threading, time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
TEXTS = ["plain", "it''s", "semi;colon", "-- no comment", "/* nor this */", "two ''quotes'' here", "", "ünï© ✓",
         "back\\slash", "new\nline", "a \"double\" one", "[bracket]", "`tick`", "ends with quote''"]


def row(r, rid):
    name = r.choice(TEXTS) + str(r.randrange(1000))
    val = r.choice([f"{r.random() * 1000!r}", str(r.randrange(-50, 50)), "NULL", f"{r.randrange(1, 9)}e{r.randrange(-3, 4)}",
                    f"-{r.random()!r}", "TRUE", "X'00ff10'"])
    return f"({rid}, {r.randrange(1000)}, {val}, '{name}')"


def script(seed, size):
    r = random.Random(seed)
    out = ["CREATE TABLE t (id INTEGER PRIMARY KEY, grp INTEGER, val, name TEXT);",
           "CREATE TABLE u (k INTEGER PRIMARY KEY, w TEXT);"]
    rid = 0
    in_txn = False
    for _ in range(size):
        kind = r.random()
        if kind < 0.55:
            n = r.choice([1, 1, 2, 10, 100, 100, 1000, 1000, 3000])
            rows = [row(r, rid + i + 1) for i in range(n)]
            what = r.random()
            if what < 0.08 and n > 1:  # a key twice: no row of the statement stays
                rows[r.randrange(1, n)] = row(r, rid + 1)
                out.append("INSERT INTO t VALUES " + ", ".join(rows) + ";")
            elif what < 0.2:  # a syntax error somewhere
                text = "INSERT INTO t VALUES " + ", ".join(rows) + ";"
                at = r.choice([7, len(text) // 2, len(text) - 3, r.randrange(len(text) - 1)])
                out.append(text[:at] + r.choice([" ) ", " , , ", " SELECT ", " 12abc ", " ( "]) + text[at:])
            else:
                rid += n
                out.append(r.choice(["INSERT INTO t VALUES ", "INSERT INTO t (id, grp, val, name) VALUES ",
                                     "insert into t values\n  ", "/* load */ INSERT INTO t VALUES "]) + ", ".join(rows) + ";")
        elif kind < 0.63:
            out.append("SELECT count(*), sum(grp), round(sum(val), 3), sum(length(name)), max(id) FROM t;")
        elif kind < 0.68:
            ids = ", ".join(str(r.randrange(1, rid + 2)) for _ in range(r.choice([5, 800])))
            out.append(f"SELECT count(*), sum(grp) FROM t WHERE id IN ({ids});")
        elif kind < 0.73:
            out.append(f"UPDATE t SET grp = grp + 1, name = name || 'x' WHERE id % 7 = {r.randrange(7)};")
        elif kind < 0.77:
            lo = r.randrange(1, rid + 2)
            out.append(f"DELETE FROM t WHERE id BETWEEN {lo} AND {lo + r.randrange(40)};")
        elif kind < 0.82:
            n = r.choice([3, 400])
            out.append("INSERT OR REPLACE INTO u VALUES " + ", ".join(f"({r.randrange(500)}, 'w{i}')" for i in range(n)) + ";")
        elif kind < 0.86:
            out.append("WITH x(a, b) AS (VALUES " + ", ".join(f"({i}, 'c{i}')" for i in range(r.choice([2, 600]))) +
                       ") INSERT OR IGNORE INTO u SELECT a + 1000, b FROM x;")
        elif kind < 0.9:
            out.append("VALUES " + ", ".join(f"({i}, 'v{r.randrange(99)}')" for i in range(r.choice([1, 500]))) + ";")
        elif kind < 0.94:
            out.append(r.choice(["-- a comment; with a semicolon\nSELECT count(*) FROM u;",
                                 "/* one; two */ SELECT sum(k) FROM u /* tail */;",
                                 "SELECT 'a;b', \"id\" FROM t ORDER BY id LIMIT 2;"]))
        elif not in_txn:
            out.append("BEGIN;")
            in_txn = True
        else:
            out.append(r.choice(["COMMIT;", "COMMIT;", "ROLLBACK;"]))
            in_txn = False
    if in_txn:
        out.append("COMMIT;")
    out.append("SELECT count(*), sum(grp), round(sum(val), 3), sum(length(name)), max(id) FROM t;")
    out.append("SELECT count(*), sum(k), sum(length(w)) FROM u;")
    return out


def run(binary, data, seed, env_more, dbpath):
    env = dict(os.environ, MINIDB_STATEMENTS_TRACE="1", **env_more)
    p = subprocess.Popen([binary, "--json"] + ([dbpath] if dbpath else []), stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    r = random.Random(seed * 7919 + 1)

    def feed():
        at = 0
        try:
            while at < len(data):
                n = r.choice([1, 100, 4096, 65536, 65536, 300000, 1 << 20, len(data)])
                p.stdin.write(data[at:at + n])
                p.stdin.flush()
                at += n
                if r.random() < 0.2:
                    time.sleep(r.random() * 0.002)
            p.stdin.close()
        except (BrokenPipeError, OSError):
            pass

    t = threading.Thread(target=feed, daemon=True)
    t.start()
    errs = []
    te = threading.Thread(target=lambda: errs.append(p.stderr.read()), daemon=True)
    te.start()
    out = p.stdout.read().decode("utf-8", "replace").split("\n")
    rc = p.wait()
    t.join()
    te.join()
    err = errs[0].decode("utf-8", "replace")
    m = re.search(r"statements ahead: (\d+) asked for, (\d+) taken", err)
    rest = "\n".join(ln for ln in err.split("\n") if ln and "minidb: statements " not in ln)
    return out, rc, rest, [int(x) for x in m.groups()] if m else [0, 0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seeds", type=int, default=10)
    ap.add_argument("--first", type=int, default=1)
    ap.add_argument("--size", type=int, default=150)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--keep", help="write the first script that differs here")
    args = ap.parse_args()
    modes = [("serial", {"MINIDB_STATEMENTS": "serial"}),
             ("ahead", {"MINIDB_STATEMENTS": "ahead"}),
             ("ahead, everything", {"MINIDB_STATEMENTS": "ahead", "MINIDB_STATEMENTS_AHEAD_MIN": "0",
                                    "MINIDB_STATEMENTS_MIN_US": "0"})]
    bad, lines, total = 0, 0, [0, 0]
    for seed in range(args.first, args.first + args.seeds):
        stmts = script(seed, args.size)
        data = ("\n".join(stmts) + "\n").encode("utf-8")
        for where in ("memory", "file"):
            problem = None
            with tempfile.TemporaryDirectory() as d:
                want = None
                for i, (label, env) in enumerate(modes):
                    got, rc, err, st = run(args.bin, data, seed + i, env, os.path.join(d, f"{i}.db") if where == "file" else None)
                    total = [x + y for x, y in zip(total, st)]
                    if rc != 0 or err:
                        problem = f"{label}: exit status {rc}, standard error: {err[:3000]}"
                    elif len(got) != len(stmts) + 1:
                        problem = f"{label}: {len(stmts)} statements, {len(got) - 1} lines"
                    elif want is None:
                        want = got
                    else:
                        for k, (x, y) in enumerate(zip(want, got)):
                            lines += 1
                            if x != y:
                                problem = f"statement {k + 1}: {stmts[k][:200]}\n    serial: {x[:400]}\n    {label}: {y[:400]}"
                                break
                    if problem:
                        break
            if problem:
                bad += 1
                print(f"DIFF seed {seed} ({where}): {problem}")
                if args.keep:
                    with open(args.keep, "wb") as f:
                        f.write(data)
                break
    print(f"{args.seeds} seeds, {lines} lines compared, {bad} differ; ahead: {total[0]} asked for, {total[1]} taken")
    if not bad and total[1] == 0:
        print("no statement was parsed ahead: nothing was tested")
        bad = 1
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
