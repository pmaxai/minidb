#!/usr/bin/env python3
"""Area first_use: method ahead must print what lazy prints. A table of 40,000 or
more rows is loaded and then changed and asked in bursts of statements with pauses
between them, some longer than the 100 ms after which method ahead makes column
copies, some ending while it is at work. The statements are the kinds whose first
run waits for something under method lazy: lookups and ranges by rowid (the order
of the rows), filters, GROUP BY and aggregates over number and text columns (the
column copies), after appends in rowid order and out of it, UPDATEs (also of the
rowid), DELETEs and transactions. Each script runs twice, MINIDB_FIRST_USE=ahead
and =lazy; the outputs must be the same bytes.

    python3 tools/probe_first_use.py [--bin ./minidb] [--rounds N] [--seed S] [--file]

Prints how many scripts and statements were compared and how often the copies were
made ahead (so a probe that never reached the method shows); exits 1 on a
difference, a report on standard error or a nonzero exit status.
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
WORDS = "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu".split()


def row(rng, i):
    name = "NULL" if rng.random() < 0.02 else "'" + rng.choice(WORDS) + str(rng.randrange(500)) + "'"
    val = "NULL" if rng.random() < 0.02 else rng.choice([str(rng.randrange(-50, 5000)), f"{rng.uniform(-10, 900):.3f}"])
    return f"({i}, {rng.randrange(1000)}, {val}, {name})"


def burst(rng, state):
    out = []
    for _ in range(rng.randint(1, 8)):
        n = state["n"]
        k = rng.randrange(22)
        if k < 3:
            out.append(f"SELECT name, val FROM big WHERE id = {rng.randrange(1, n + 50)};")
        elif k < 5:
            a = rng.randrange(1, n)
            out.append(f"SELECT count(*), sum(grp), min(name) FROM big WHERE id BETWEEN {a} AND {a + rng.randrange(5000)};")
        elif k < 7:
            m = rng.choice([2, 7, 50, 300])
            out.append(f"SELECT grp % {m}, count(*), sum(val), min(name), max(name) FROM big GROUP BY grp % {m} ORDER BY 1;")
        elif k < 9:
            out.append(f"SELECT count(*), total(val) FROM big WHERE grp {rng.choice(['<', '=', '>='])} {rng.randrange(1000)};")
        elif k == 9:
            out.append(f"SELECT count(*), min(id), max(id) FROM big WHERE name {rng.choice(['<', '=', '>'])} '{rng.choice(WORDS)}{rng.randrange(500)}';")
        elif k == 10:
            out.append(f"SELECT id FROM big WHERE val > {rng.randrange(4000)} AND grp < {rng.randrange(1000)} ORDER BY id LIMIT 5;")
        elif k == 11:
            out.append("SELECT count(*), count(val), count(name), sum(grp), typeof(max(val)) FROM big;")
        elif k < 14:  # appended in rowid order
            m = rng.randint(1, 2000)
            out.append("INSERT INTO big VALUES " + ", ".join(row(rng, n + 1 + j) for j in range(m)) + ";")
            state["n"] = n + m
        elif k == 14:  # … and out of it
            out.append(f"INSERT OR REPLACE INTO big VALUES {row(rng, rng.randrange(1, n))}, {row(rng, -rng.randrange(1, 10 ** 6))};")
        elif k == 15:
            a = rng.randrange(1, n)
            out.append(f"UPDATE big SET val = val + 1, name = name || 'x' WHERE id BETWEEN {a} AND {a + rng.randrange(300)};")
        elif k == 16:
            out.append(f"UPDATE OR IGNORE big SET id = id + {rng.choice([10 ** 7, -(10 ** 7)])} WHERE id = {rng.randrange(1, n)};")
        elif k == 17:
            a = rng.randrange(1, n)
            out.append(f"DELETE FROM big WHERE id BETWEEN {a} AND {a + rng.randrange(200)};")
        elif k == 18:
            out.append(f"DELETE FROM big WHERE grp = {rng.randrange(1000)} AND val < {rng.randrange(100)};")
        elif k == 19:
            a = rng.randrange(1, n)
            out += ["BEGIN;", f"UPDATE big SET grp = grp + 1 WHERE id BETWEEN {a} AND {a + 500};",
                    f"SELECT sum(grp), count(*) FROM big WHERE grp < {rng.randrange(1000)};",
                    rng.choice(["COMMIT;", "ROLLBACK;"])]
        elif k == 20:
            out.append(f"SELECT name FROM big WHERE id IN ({rng.randrange(1, n)}, {rng.randrange(1, n)}, {-rng.randrange(1, 10 ** 6)}) ORDER BY id;")
        else:
            out.append(f"SELECT id, grp FROM big ORDER BY id DESC LIMIT 3;")
    return out


def run(binary, path, bursts, env):
    """Sends the bursts with their pauses; returns (stdout, exit status, stderr without trace lines, times the copies were made)."""
    p = subprocess.Popen([binary, "--json"] + ([path] if path else []), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, env=env)
    got = []
    reader = threading.Thread(target=lambda: got.append(p.stdout.read()), daemon=True)
    reader.start()
    errs = []
    err_reader = threading.Thread(target=lambda: errs.append(p.stderr.read()), daemon=True)
    err_reader.start()
    for pause, stmts in bursts:
        p.stdin.write(("\n".join(stmts) + "\n").encode())
        p.stdin.flush()
        time.sleep(pause)
    p.stdin.close()
    p.wait()
    reader.join()
    err_reader.join()
    err = errs[0] if errs else b""
    made = err.count(b"first_use ahead: column copies made")
    rest = b"\n".join(line for line in err.splitlines() if not line.startswith(b"minidb: "))
    return got[0] if got else b"", p.returncode, rest, made


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--file", action="store_true", help="on a database file (a new one for each run)")
    args = ap.parse_args()
    rng = random.Random(args.seed)
    base = dict(os.environ)
    base.pop("MINIDB_FIRST_USE", None)
    base["MINIDB_FIRST_USE_TRACE"] = "1"
    statements = made = differ = 0
    for r in range(args.rounds):
        n = rng.choice([40000, 70000, 140000])
        state = {"n": n}
        load = ["CREATE TABLE big (id INTEGER PRIMARY KEY, grp INTEGER, val REAL, name TEXT);", "BEGIN;"]
        for start in range(1, n + 1, 1000):
            load.append("INSERT INTO big VALUES " + ", ".join(row(rng, i) for i in range(start, start + 1000)) + ";")
        load.append("COMMIT;")
        if rng.random() < 0.5:
            load.append("CREATE INDEX big_val ON big (val);")
        # pauses: none, short of the 100 ms, just past them (the copies are being made), well past them
        bursts = [(rng.choice([0.0, 0.25]), load)]
        for _ in range(rng.randint(8, 16)):
            bursts.append((rng.choice([0.0, 0.0, 0.05, 0.101, 0.103, 0.11, 0.13, 0.25]), burst(rng, state)))
        outs = []
        for method in ("ahead", "lazy"):
            with tempfile.TemporaryDirectory() as d:
                outs.append(run(args.bin, os.path.join(d, "t.db") if args.file else None, bursts, dict(base, MINIDB_FIRST_USE=method)))
        made += outs[0][3]
        statements += sum(len(b) for _, b in bursts)
        bad = outs[0][0] != outs[1][0] or any(o[1] != 0 or o[2] for o in outs)
        if not bad:
            continue
        differ += 1
        path = f"/tmp/probe_first_use.{args.seed}.{r}.sql"
        with open(path, "w") as f:
            for pause, b in bursts:
                f.write("\n".join(b) + f"\n-- pause {pause}\n")
        a, b = outs[0][0].splitlines(), outs[1][0].splitlines()
        line = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
        print(f"ahead differs from lazy: script {path}, answer {line + 1} of {len(a)} / {len(b)}; exit {outs[0][1]} / {outs[1][1]}; "
              f"{(outs[0][2] or outs[1][2])[:300].decode('utf-8', 'replace')}")
    print(f"{args.rounds} scripts, {statements} statements, copies made ahead {made} times; {differ} differ")
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
