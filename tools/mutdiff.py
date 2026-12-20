#!/usr/bin/env python3
"""Mutation differential test (SPEC hard rule 2: SQLite as a reference
for tools): the public SQL tests of stages 1, 2, 4, 5 and 6 with their
literals changed at random (numbers nudged or swapped for other kinds,
strings changed), run through minidb and Python's sqlite3, compared
statement by statement: ok/error, and rows (sorted unless the query has
ORDER BY; numbers by value, reals to 1e-9). Like hidden tests made the
same way from other data. Prints the differing statements (deduplicated
by file and statement) and a summary.

usage: tools/mutdiff.py [--bin ./minidb] [--rounds 3] [--seed 1] [--stages 1,2,4,5,6] [--p 0.15]
                        [--ops 0.1]  (also swap keywords/operators: ASC/DESC, MIN/MAX, < <= …)
"""
import argparse
import glob
import json
import os
import random
import re
import sqlite3
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "tests"))
import run as testrun  # noqa: E402

TOKEN = re.compile(r"'(?:[^']|'')*'|[xX]'[0-9a-fA-F]*'|\b\d+\.\d+\b|\b\d+\b|\"[^\"]*\"|[A-Za-z_][A-Za-z0-9_]*"
                   r"|<=|>=|<>|!=|==|\|\||.", re.S)
# --ops: words and operators swapped within a group (the query changes,
# as hidden tests use other queries, not only other data)
SWAPS = [["ASC", "DESC"], ["MIN", "MAX"], ["SUM", "TOTAL", "AVG", "COUNT"], ["AND", "OR"],
         ["UNION", "INTERSECT", "EXCEPT"], ["LEFT", "INNER"], ["UPPER", "LOWER"], ["FIRST", "LAST"],
         ["<", "<=", ">", ">=", "=", "!="], ["+", "-", "*"], ["/", "%"]]
SWAP_OF = {w: g for g in SWAPS for w in g}


def mutate(sql, r, p, pops=0.0):
    """Changes some literals (and with pops some words and operators);
    identifiers stay."""
    out = []
    for tok in TOKEN.findall(sql):
        g = SWAP_OF.get(tok.upper())
        if g and pops and r.random() < pops:
            out.append(r.choice([w for w in g if w != tok.upper()]))
            continue
        if r.random() >= p:
            out.append(tok)
            continue
        if tok.startswith("'"):
            body = tok[1:-1].replace("''", "'")
            k = r.random()
            if k < 0.3 and body:
                i = r.randrange(len(body))
                body = body[:i] + r.choice("aZ0 %_é") + body[i + 1:]
            elif k < 0.5:
                body = body.upper() if r.random() < 0.5 else body.lower()
            elif k < 0.6:
                body = str(r.randint(-5, 30))
            elif k < 0.7:
                body = ""
            out.append("'" + body.replace("'", "''") + "'")
        elif re.fullmatch(r"\d+\.\d+", tok):
            # (never negative: after a minus sign "--" would start a comment)
            out.append(r.choice([tok, str(round(float(tok) * r.choice([0.5, 2, 1.5]), 3)), "0.0", str(r.randint(0, 9))]))
        elif re.fullmatch(r"\d+", tok):
            v = int(tok)
            out.append(str(r.choice([v + 1, max(v - 1, 0), v * 2, 0, v + 100, 3, 9223372036854775807])))
        else:
            out.append(tok)
    return "".join(out)


def norm_sqlite(v):
    if isinstance(v, bytes):
        return {"blob": v.hex()}
    return v


def rows_equal(exp, got):
    if exp is None or got is None or len(exp) != len(got):
        return exp == got
    for er, gr in zip(exp, got):
        if len(er) != len(gr):
            return False
        for a, b in zip(er, gr):
            if not testrun.values_equal(a, b, 1e-9):
                return False
    return True


def limit_memory():
    import resource
    resource.setrlimit(resource.RLIMIT_AS, (3 << 30, 3 << 30))


def run_case(binp, stmts):
    out = subprocess.run([binp, "--json"], input="\n".join(s if s.rstrip().endswith(";") else s + ";" for s in stmts) + "\n",
                         capture_output=True, text=True, errors="replace", timeout=60,
                         preexec_fn=limit_memory).stdout.strip().split("\n")  # (as tests/run.py decodes)
    return [json.loads(x) for x in out if x.strip()]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--stages", default="1,2,4,5,6")
    ap.add_argument("--p", type=float, default=0.15)
    ap.add_argument("--ops", type=float, default=0.0, help="chance to swap a keyword/operator within its group")
    args = ap.parse_args()
    r = random.Random(args.seed)
    files = []
    for s in args.stages.split(","):
        files += sorted(glob.glob(os.path.join(REPO, "tests", f"stage{s}", "*.test")))
    total = diff = 0
    seen = set()
    for path in files:
        blocks = [b for b in testrun.parse_test_file(path) if b.kind in ("statement", "query")]
        for rnd in range(args.rounds):
            stmts = [mutate(b.sql, r, args.p, args.ops) if rnd else b.sql for b in blocks]
            try:
                mine = run_case(args.bin, stmts)
            except (subprocess.TimeoutExpired, json.JSONDecodeError) as e:
                print("PROBLEM", os.path.basename(path), "round", rnd, e)
                diff += 1
                continue
            if len(mine) != len(stmts):
                print("PROBLEM", os.path.basename(path), "round", rnd, "outputs", len(mine), "for", len(stmts))
                with open(f"/tmp/mutdiff-{os.path.basename(path)}-{rnd}.sql", "w") as f:
                    f.write("\n".join(s if s.rstrip().endswith(";") else s + ";" for s in stmts) + "\n")
                diff += 1
                continue
            db = sqlite3.connect(":memory:", isolation_level=None)  # (explicit BEGIN/COMMIT as written)
            db.text_factory = lambda b: b.decode("utf-8", "replace")  # (text from blobs need not be UTF-8)
            steps = [0]

            def budget():  # a runaway query (a mutated recursion bound) is cut off
                steps[0] += 1
                return 1 if steps[0] > 20000 else 0
            db.set_progress_handler(budget, 1000)
            for st, m in zip(stmts, mine):
                total += 1
                steps[0] = 0
                try:
                    cur = db.execute(st)
                    ref = [[norm_sqlite(v) for v in row] for row in cur.fetchall()]
                    ref_ok = True
                except (sqlite3.Error, OverflowError, ValueError) as e:
                    ref, ref_ok = None, False
                    if "no such function" in str(e) or "no such module" in str(e) or "interrupted" in str(e):
                        break  # (a function SQLite lacks here, or a runaway query: skip the rest)
                mine_ok = bool(m.get("ok"))
                got = m.get("rows")
                if mine_ok != ref_ok:
                    same = False
                elif not ref_ok:
                    same = True
                elif got is None:
                    same = ref == []  # a statement: no rows on either side
                else:
                    if "ORDER BY" not in st.upper():
                        ref = sorted(ref, key=testrun.sort_key)
                        got = sorted(got, key=testrun.sort_key)
                    same = rows_equal(ref, got)
                if not same:
                    key = (os.path.basename(path), st)
                    diff += 1
                    if key not in seen:
                        seen.add(key)
                        print("DIFF", os.path.basename(path), "|", st[:300].replace("\n", " "))
                        print("   sqlite", "error" if not ref_ok else json.dumps(ref[:5], ensure_ascii=False)[:300])
                        print("   minidb", json.dumps(m.get("rows", [])[:5], ensure_ascii=False)[:300] if m.get("ok")
                              else "error: " + (m.get("error") or {}).get("message", ""))
                    break  # the states may part from here: next round
    print(f"{total} statements, {diff} differ ({len(seen)} distinct)")
    return 1 if diff else 0


if __name__ == "__main__":
    sys.exit(main())
