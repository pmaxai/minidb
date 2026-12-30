#!/usr/bin/env python3
"""Misspelt names in the queries of the public tests: the error must have the
right code (no_such_table, _column, _function), point to the misspelt name
(line and column of the whole input), and its hint must hold the right one
(SPEC stage 9: the closest name, at most 2 edits away).

usage: tools/probe_typos.py [--bin ./minidb] [--rounds 3] [--seed 1] [--show 10]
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

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import run as testrun  # noqa: E402
from param_shell import TOKEN  # noqa: E402

FUNCTIONS = set("""abs avg changes char coalesce count date datetime format glob group_concat hex ifnull iif instr json json_array json_each json_extract
json_group_array json_object julianday last_insert_rowid length lower ltrim max min nullif printf quote replace round row_number rtrim sign
strftime string_agg substr sum time total trim typeof unicode unixepoch upper vec_distance_cosine vec_distance_l2 vector vec_dims bm25 highlight""".split())


def edits(a, b):
    prev = list(range(len(b) + 1))
    for i, x in enumerate(a, 1):
        cur = [i]
        for j, y in enumerate(b, 1):
            cur.append(min(prev[j] + 1, cur[-1] + 1, prev[j - 1] + (x != y)))
        prev = cur
    return prev[-1]


def misspell(r, name):
    i = r.randrange(len(name))
    c = r.choice("abcdefghijklmnopqrstuvwxyz")
    return r.choice([name[:i] + name[i + 1:], name[:i] + c + name[i:], name[:i] + c + name[i + 1:], name[:i] + name[i:i + 2][::-1] + name[i + 2:]])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--show", type=int, default=10)
    a = ap.parse_args()
    r = random.Random(a.seed)
    functions = {x[0] for x in sqlite3.connect(":memory:").execute("SELECT name FROM pragma_function_list")}
    total = bad = 0
    for path in sorted(glob.glob(os.path.join(ROOT, "tests", "stage*", "*.test"))):
        if "read_vectors" in path:
            continue
        blocks = [b for b in testrun.parse_test_file(path) if b.kind in ("statement", "query")]
        for _ in range(a.rounds):
            db = sqlite3.connect(":memory:", isolation_level=None)
            text, line, want = "", 1, []  # (per statement: None or what its error must say)
            for b in blocks:
                sql = b.sql.rstrip()
                if not sql.endswith(";"):
                    sql += ";"
                names = {"no_such_table": set(), "no_such_column": set()}
                try:
                    for (t,) in db.execute("SELECT name FROM sqlite_schema WHERE type IN ('table', 'view')").fetchall():
                        names["no_such_table"].add(t.lower())
                        names["no_such_column"].update(c[1].lower() for c in db.execute(f'PRAGMA table_info("{t}")'))
                except sqlite3.Error:
                    pass
                toks = TOKEN.findall(sql)
                if b.kind == "query" and re.match(r"\s*SELECT\b", sql, re.I) and r.random() < 0.5:
                    alias = {toks[i + 2].lower() for i in range(len(toks) - 2) if toks[i].upper() == "AS"}
                    spots = []
                    for i, t in enumerate(toks):
                        low = t.lower()
                        before = "".join(toks[:i]).rstrip()[-6:].upper()
                        after = "".join(toks[i + 1:]).lstrip()[:1]
                        if before.endswith("AS") or low in alias or not re.fullmatch(r"[a-z_]\w+", low):
                            continue
                        if after == "(" and low in FUNCTIONS:
                            spots.append((i, "no_such_function"))
                        elif re.search(r"(FROM|JOIN)$", before) and low in names["no_such_table"] and after != ".":
                            spots.append((i, "no_such_table"))
                        elif low in names["no_such_column"] and low not in names["no_such_table"] and after not in ("(", ".") and not re.search(r"(FROM|JOIN)$", before):
                            spots.append((i, "no_such_column"))
                    if spots:
                        i, code = r.choice(spots)
                        wrong = misspell(r, toks[i])
                        known = names["no_such_table"] | names["no_such_column"] | FUNCTIONS | alias | functions
                        if len(wrong) > 2 and wrong.lower() not in known | {"oid", "rowid"} and wrong.upper() not in testrun.__dict__.get("KEYWORDS", ()) and re.fullmatch(r"[A-Za-z_]\w*", wrong):
                            head = "".join(toks[:i])
                            at = (line + head.count("\n"), len(head) - (head.rfind("\n") + 1) + 1)
                            q = head + wrong + "".join(toks[i + 1:])
                            text += q + "\n"
                            line += q.count("\n") + 1
                            pool = FUNCTIONS if code == "no_such_function" else names[code]
                            nearest = edits(wrong.lower(), toks[i].lower())
                            ties = [n for n in pool if edits(wrong.lower(), n) <= nearest]
                            table = re.search(r"\w+\.$", head)  # (t.colunm: the error points to t)
                            want.append((q, code, at, (at[0], at[1] - len(table.group())) if table else at, toks[i], len(ties) == 1))
                text += sql + "\n"
                line += sql.count("\n") + 1
                want.append(None)
                try:
                    db.execute(b.sql).fetchall()
                except (sqlite3.Error, OverflowError, ValueError):
                    pass
            p = subprocess.run([a.bin, "--json"], input=text, capture_output=True, text=True, errors="replace", timeout=300)
            if p.returncode < 0 or "Sanitizer" in p.stderr:
                bad += 1
                print(f"{os.path.basename(path)}: crash ({p.returncode}) {p.stderr[:300]}")
            out = p.stdout.splitlines()
            if len(out) != len(want):
                continue  # (a keyword came out: the statement is another one)
            for w, o in zip(want, out):
                if not w:
                    continue
                q, code, at, qualified, name, clear = w
                total += 1
                e = json.loads(o).get("error")
                if not e:
                    problem = "no error"
                elif e["code"] == "syntax_error" and code != e["code"]:
                    continue  # (it became a keyword)
                elif e["code"] != code and not (code != "no_such_table" and e["code"] == "no_such_table"):  # (FROM json_eac(…))
                    problem = f"code {e['code']}, not {code}"
                elif (e["line"], e["column"]) not in (at, qualified):
                    problem = f"at {e['line']}:{e['column']}, not {at[0]}:{at[1]}"
                elif clear and name.lower() not in e["hint"].lower():
                    problem = f"the hint lacks {name}: {e['hint'][:200]}"
                else:
                    continue
                bad += 1
                if bad <= a.show:
                    print(f"{os.path.basename(path)}: {q[:300]}\n  {problem}\n  {json.dumps(e)[:400]}")
    print(f"{total} misspelt names, {bad} problems")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
