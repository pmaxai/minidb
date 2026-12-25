#!/usr/bin/env python3
"""Errors around the statements of the public tests: each is broken in some
way (a word left out, doubled, swapped or misspelled, another name, one
argument more or less, a literal of another type), and what minidb says is
held against what sqlite3 says: does it fail at all, does the code fit
SQLite's message, is it the same message. Prints how often which messages
stand against which, the odd pairs first.

Only what SQLite 3.45 and this Python's SQLite agree on counts.

usage: tools/around_errors.py [--bin ./minidb] [--seed 1] [--each 3] [--stages 1,2,4,5,8,13] [--messages]
--messages: also where the code fits, but the message is another"""
import argparse
import collections
import glob
import json
import os
import random
import re
import sqlite3
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from around import old_answers, run  # noqa: E402
from mutdiff import REPO, testrun  # noqa: E402

TOKEN = re.compile(r"\s+|--[^\n]*|'(?:[^']|'')*'|\"[^\"]*\"|\w+(?:\.\d+)?|<>|<=|>=|\|\||!=|.", re.S)
WORDS = ["SELECT", "FROM", "WHERE", "GROUP", "BY", "ORDER", "LIMIT", "AS", "ON", "JOIN", "AND", "NOT", "NULL", "(", ")", ",", "=", "*", "a", "id", "t", "1", "'x'", "IN", "CASE", "END", "UNION", "VALUES", "SET", ".", "OVER", "DISTINCT"]
# SQLite's messages, and the codes that fit them
CODES = [(r"^no such table|^no such view", "no_such_table"), (r"^no such column|has no column named", "no_such_column"), (r"^ambiguous column", "ambiguous_column"),
         (r"^no such function", "no_such_function|no_such_column"), (r"^wrong number of arguments", "wrong_argument_count"), (r"^misuse of|^aggregate functions are not|^window functions? ", "misuse_of_aggregate"),
         (r"syntax error|incomplete input|unrecognized token", "syntax_error"), (r"^UNIQUE constraint failed", "unique_violation|primary_key_violation"), (r"^NOT NULL constraint", "not_null_violation"),
         (r"^CHECK constraint|^cannot store", "check_violation"), (r"^FOREIGN KEY constraint", "foreign_key_violation|check_violation"), (r"^there is already an index|^index .* already exists", "index_exists"),
         (r"^table .* already exists|^view .* already exists|^there is already", "table_exists|syntax_error"), (r"^no such index", "no_such_index|syntax_error"), (r"^no such savepoint|transaction", "transaction_error"),
         (r"^no such collation|^no such module|values for|values were supplied|same number of result columns|sub-select returns|term out of range|does not match any column|^a GROUP BY|^HAVING|row value misused|DISTINCT|^no tables|^bad JSON|^malformed|^duplicate column|^ON CONFLICT|^cannot modify|^unknown join|all VALUES|datatype mismatch", "syntax_error|primary_key_violation"),
         (r"^cannot join using", "no_such_column"), (r"requires an? (even|odd)", "wrong_argument_count")]


def broken(sql, r, names):
    toks = [t for t in TOKEN.findall(sql.strip().rstrip(";"))]
    at = [i for i, t in enumerate(toks) if t.strip() and not t.startswith("--")]
    if len(at) < 2:
        return sql
    i = r.choice(at)
    k = r.randrange(11)
    words = [j for j in at if re.fullmatch(r"[A-Za-z_]\w*", toks[j])]
    if k == 0:
        toks[i] = ""
    elif k == 1:
        toks[i] += " " + toks[i]
    elif k == 2:
        j = r.choice(at)
        toks[i], toks[j] = toks[j], toks[i]
    elif k == 3 and words:
        j = r.choice(words)
        w = toks[j]
        p = r.randrange(len(w))
        toks[j] = w[:p] + r.choice(["", "x", w[p] * 2]) + w[p + 1:]
    elif k in (4, 5) and words:
        toks[r.choice(words)] = r.choice(names)
    elif k == 6:
        toks[i] = r.choice(WORDS)
    elif k == 7:
        toks[i] += " " + r.choice(WORDS)
    elif k == 8 and ")" in toks:
        toks[r.choice([j for j in at if toks[j] == ")"])] = r.choice([", 1)", ", a, b)"])
    elif k == 9:
        toks = toks[:i]
    elif k == 10 and "," in toks:
        toks[r.choice([j for j in at if toks[j] == ","])] = r.choice(["", ", ,", " AND ", " = "])
    return "".join(toks)


def pattern(m):
    m = re.sub(r"\"[^\"]*\"|'[^']*'", "'…'", m)
    m = re.sub(r"(no such (?:column|table|function|index|savepoint|collation sequence|view|module): ).*", r"\1…", m)
    m = re.sub(r"(ambiguous column name: |UNIQUE constraint failed: |NOT NULL constraint failed: |CHECK constraint failed: ).*", r"\1…", m, flags=re.S)
    m = re.sub(r"\b\w+\(\)", "f()", m)
    m = re.sub(r"(table |index |view |trigger )(?!constraint|or\b|expected)\S+", r"\1…", m)
    return re.sub(r"\d+", "N", m)[:110]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--each", type=int, default=3)
    ap.add_argument("--stages", default="1,2,4,5,8,13")
    ap.add_argument("--messages", action="store_true")
    ap.add_argument("--show", type=int, default=60)
    args = ap.parse_args()
    r = random.Random(args.seed)
    seen = collections.defaultdict(lambda: [0, ""])
    total = failed = 0
    for s in args.stages.split(","):
        for path in sorted(glob.glob(os.path.join(REPO, "tests", "stage" + s, "*.test"))):
            blocks = [b.sql for b in testrun.parse_test_file(path) if b.kind in ("statement", "query")]
            db = sqlite3.connect(":memory:", isolation_level=None, cached_statements=0)
            db.text_factory = lambda b: b.decode("utf-8", "replace")
            steps = [0]
            db.set_progress_handler(lambda: steps.__setitem__(0, steps[0] + 1) or steps[0] > 3000, 1000)
            names = [w for b in blocks for w in re.findall(r"[A-Za-z_]\w*", re.sub(r"'(?:[^']|'')*'", "", b))] or ["a"]
            stmts, refs = [], []

            def do(sql):
                steps[0] = 0
                try:
                    db.execute(sql).fetchall()
                    e = None
                except (sqlite3.Error, OverflowError, ValueError) as x:
                    e = str(x)
                if e and re.search("interrupted|one statement at a time|null character|unable to use function", e):
                    return e
                stmts.append(sql)
                refs.append(e)
                return e
            for sql in blocks:
                if not re.sub(r"--[^\n]*|/\*.*?\*/", "", sql, flags=re.S).strip():
                    continue
                if re.search(r"minidb_|vec_|embed|PRAGMA|BRANCH|EXPLAIN|MATCH|fts5|VECTOR", sql, re.I):
                    continue
                e = do(sql)
                if e and "no such function" in e:
                    break
                for _ in range(args.each):
                    b = broken(sql, r, names)
                    if ";" in b or "--" in b or "/*" in b or not re.sub(r"--[^\n]*|/\*.*?\*/", "", b).strip() or re.search(r"PRAGMA|ATTACH|DETACH|VACUUM|EXPLAIN|REINDEX|ANALYZE|TRIGGER|'[^']*$|\bBEGIN\b|\bCOMMIT\b|\bEND\s*$|ROLLBACK|SAVEPOINT|RELEASE|sqlite_|random|load_ext", b, re.I):
                        continue
                    do("SAVEPOINT zz")
                    do(b)
                    if not db.in_transaction:
                        do("BEGIN")
                    else:
                        do("ROLLBACK TO zz")
                        do("RELEASE zz")
            mine = run(args.bin, stmts, None)
            if len(mine) != len(stmts):
                print("PROBLEM", path, len(mine), "answers for", len(stmts))
                continue
            old = old_answers(stmts)
            for st, e, m, o in zip(stmts, refs, mine, old):
                total += 1
                if o is not None and isinstance(o, str) != (e is not None):
                    continue
                if isinstance(o, str) and o != "error: " + e:
                    continue  # (the versions say it differently)
                got = m.get("error") or {}
                if e is None and m["ok"]:
                    continue
                failed += 1
                said = got.get("message", "")
                fits = e is not None and not m["ok"]
                if fits:
                    want = [c for p, c in CODES if re.search(p, e)]
                    fits = bool(want) and got["code"] in want[0].split("|")
                if fits and (not args.messages or said == e):
                    continue
                k = (not fits, pattern(e) if e else "(fine)", got.get("code", "(fine)"), pattern(said))
                seen[k][0] += 1
                if not seen[k][1] or len(st) < len(seen[k][1]):
                    seen[k][1] = st
    for (odd, e, code, said), (n, st) in sorted(seen.items(), key=lambda x: (not x[0][0], -x[1][0]))[:args.show]:
        print("%5d %s sqlite: %s\n        minidb: %s: %s\n        %s" % (n, "ODD" if odd else "   ", e, code, said, re.sub(r"\s+", " ", st)[:260]))
    odd = sum(n for (o, *_), (n, _) in seen.items() if o)
    print("%d statements, %d fail somewhere, %d with a code that does not fit" % (total, failed, odd))


if __name__ == "__main__":
    main()
