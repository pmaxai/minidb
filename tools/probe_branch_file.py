#!/usr/bin/env python3
"""Branches in a file against branches in memory (stage 10).

Random statements (tables, rows, CREATE/USE/DROP BRANCH, transactions) run
once in one in-memory session and once against a database file split into
several sessions (each restarted with --branch <current branch>). Every
answer must be the same. Usage: probe_branch_file.py [N] [BIN] [SEED]"""
import json, os, random, subprocess, sys, tempfile

N = int(sys.argv[1]) if len(sys.argv) > 1 else 50
BIN = sys.argv[2] if len(sys.argv) > 2 else "./minidb"
SEED = int(sys.argv[3]) if len(sys.argv) > 3 else 1


def run(stmts, path=None, branch=None):
    args = [BIN, "--json"] + (["--branch", branch] if branch else []) + ([path] if path else [])
    p = subprocess.run(args, input="".join(s + "\n" for s in stmts), capture_output=True, text=True)
    if p.returncode not in (0, 1) or "ERROR" in p.stderr or "runtime error" in p.stderr:
        print("CRASH/report:", p.returncode, p.stderr[:2000])
        sys.exit(2)
    outs = [json.loads(l) for l in p.stdout.splitlines() if l.strip()]
    for o in outs:  # sessions split the input: positions differ
        o.get("error", {}).pop("line", None)
        o.get("error", {}).pop("column", None)
    return outs


def case(rng):
    branches, cur, intxn, stmts = ["main"], "main", False, []
    tables = ["t", "u"]
    for _ in range(rng.randint(10, 60)):
        r = rng.random()
        t = rng.choice(tables)
        if r < 0.08:
            name = "b%d" % rng.randint(0, 6)
            src = rng.choice(branches)
            stmts.append("CREATE BRANCH %s%s;" % (name, " FROM " + src if rng.random() < 0.4 else ""))
            if name not in branches:
                branches.append(name)
        elif r < 0.18 and not intxn:
            cur = rng.choice(branches)
            stmts.append("USE BRANCH %s;" % cur)
        elif r < 0.22:
            b = rng.choice(branches)
            stmts.append("DROP BRANCH %s;" % b)
            if b not in ("main", cur):
                branches.remove(b)
        elif r < 0.245:
            stmts.append("CREATE TABLE %s(a INTEGER PRIMARY KEY, b TEXT, c);" % t)
        elif r < 0.255:
            stmts.append(rng.choice(["ALTER TABLE %s ADD COLUMN d%d DEFAULT %d;" % (t, rng.randint(0, 3), rng.randint(0, 9)),
                                     "ALTER TABLE %s DROP COLUMN d%d;" % (t, rng.randint(0, 3)),
                                     "ALTER TABLE %s RENAME COLUMN c TO c2;" % t,
                                     "ALTER TABLE %s RENAME COLUMN c2 TO c;" % t]))
        elif r < 0.27:
            stmts.append(rng.choice(["CREATE INDEX ix_%s ON %s(c);" % (t, t), "DROP INDEX ix_%s;" % t,
                                     "CREATE UNIQUE INDEX ux_%s ON %s(b);" % (t, t)]))
        elif r < 0.29:
            stmts.append("DROP TABLE %s;" % t)
        elif r < 0.50:
            vals = ",".join("(%d,'%s',%s)" % (rng.randint(1, 120), rng.choice("xyzw") * rng.randint(1, 900),
                                              rng.choice(["NULL", str(rng.randint(-5, 5)), "1.5"]))
                            for _ in range(rng.randint(1, 30)))
            stmts.append("INSERT OR REPLACE INTO %s VALUES %s;" % (t, vals))
        elif r < 0.58:
            stmts.append("UPDATE %s SET c = coalesce(c, 0) + 1 WHERE a %% %d = 0;" % (t, rng.randint(1, 5)))
            if rng.random() < 0.3:
                stmts.append("SELECT * FROM %s WHERE c = %d ORDER BY a;" % (t, rng.randint(0, 3)))
        elif r < 0.64:
            stmts.append("DELETE FROM %s WHERE a > %d;" % (t, rng.randint(1, 120)))
        elif r < 0.68 and not intxn:
            stmts.append("BEGIN;")
            intxn = True
        elif r < 0.72 and intxn:
            stmts.append(rng.choice(["COMMIT;", "ROLLBACK;"]))
            intxn = False
        else:
            stmts.append("SELECT a, length(b), c FROM %s ORDER BY a;" % t)
    if intxn:
        stmts.append("COMMIT;")
    stmts.append("SELECT * FROM minidb_branches ORDER BY name;")
    for b in branches:
        stmts.append("USE BRANCH %s;" % b)
        for t in tables:
            stmts.append("SELECT * FROM %s ORDER BY a;" % t)
        stmts.append("SELECT type, name, table_name, sql FROM minidb_schema ORDER BY name;")
    return stmts


def branch_after(stmts, outs):
    cur = "main"
    for s, o in zip(stmts, outs):
        if s.startswith("USE BRANCH") and o.get("ok"):
            cur = s.split()[2].rstrip(";")
    return cur


rng = random.Random(SEED)
bad = 0
for i in range(N):
    stmts = case(rng)
    want = run(stmts)
    fd, path = tempfile.mkstemp(suffix=".db")
    os.close(fd)
    os.unlink(path)
    got, pos, cur = [], 0, None
    while pos < len(stmts):
        # split only outside transactions (a session end rolls back)
        cut = min(len(stmts), pos + rng.randint(1, 15))
        depth = 0
        for s in stmts[:cut]:
            depth = 1 if s == "BEGIN;" else 0 if s in ("COMMIT;", "ROLLBACK;") else depth
        while depth and cut < len(stmts):
            s = stmts[cut]
            cut += 1
            if s in ("COMMIT;", "ROLLBACK;"):
                depth = 0
        part = run(stmts[pos:cut], path, cur)
        got += part
        cur = branch_after(stmts[pos:cut], part) if any(s.startswith("USE BRANCH") for s in stmts[pos:cut]) else cur
        pos = cut
    os.unlink(path)
    if got != want:
        bad += 1
        for k, (s, a, b) in enumerate(zip(stmts, want, got)):
            if a != b:
                print("case %d differs at %d: %s\n  memory %s\n  file   %s" % (i, k, s, a, b))
                break
        if bad > 3:
            break
print("%d cases, %d differ" % (N, bad))
sys.exit(1 if bad else 0)
