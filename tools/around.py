#!/usr/bin/env python3
"""Queries around the queries of the public tests: every query of a test file
is run as it stands (or with changed literals: --rounds, as mutdiff.py), and
then as a part of others: in WITH, FROM, a view, a table made from it; with
conditions on its columns, groups, windows, joins with itself, compounds,
functions of its values. SQLite tells the answers (tools/mutdiff.py compares
the same way). Like hidden tests that use the same tables in other queries.

Only what SQLite 3.45 and this Python's SQLite agree on counts.

usage: tools/around.py [--bin ./minidb] [--seed 1] [--rounds 1] [--each 3]
                       [--stages 1,2,4,5,6,8,13] [--file] [--ties]
--each N: so many queries around each one; --keep DIR: a script for each difference; --file: the statements are run on
a database file, a new process for every ten;
--tables: the tables of the files get other types, collations, constraints, keys;
--ties: mostly queries with equal rows in their ORDER BY (of these 1 in 2,000 come
in another order than SQLite has them)."""
import argparse
import glob
import json
import os
import random
import re
import sqlite3
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mutdiff import REPO, limit_memory, mutate, norm_sqlite, rows_equal, testrun  # noqa: E402
from two_sqlites import OLD  # noqa: E402

FUNCS = ["length(%s)", "upper(%s)", "lower(%s)", "typeof(%s)", "quote(%s)", "hex(%s)", "abs(%s)", "round(%s, 1)", "substr(%s, 2)", "substr(%s, -2, 1)",
         "CAST(%s AS TEXT)", "CAST(%s AS INTEGER)", "CAST(%s AS REAL)", "-%s", "%s + 1", "%s || '!'", "NOT %s", "%s IS NULL", "coalesce(%s, 'none')", "nullif(%s, 1)",
         "%s * 2", "%s / 2", "%s %% 3", "trim(%s)", "instr(%s, 'a')", "replace(%s, 'a', 'b')", "%s LIKE 'a%%'", "%s BETWEEN 1 AND 5", "iif(%s, 'y', 'n')",
         "json_quote(%s)", "printf('%%s|%%d', %s, 7)", "unicode(%s)", "%s COLLATE NOCASE = 'A'", "sign(%s)", "max(%s, 2)", "min(%s, 'b')"]
AGGS = ["count(%s)", "sum(%s)", "min(%s)", "max(%s)", "avg(%s)", "total(%s)", "count(DISTINCT %s)", "group_concat(DISTINCT %s)", "sum(%s) FILTER (WHERE %s > 1)"]


def literal(v):
    if v is None:
        return "NULL"
    if isinstance(v, bytes):
        return "X'%s'" % v.hex()
    if isinstance(v, str):
        return "'%s'" % v.replace("'", "''")
    if isinstance(v, float) and (v != v or v in (float("inf"), float("-inf"))):
        return "9e999"
    return repr(v)


def other_table(sql, r):
    """CREATE TABLE with other types, collations, constraints, or WITHOUT ROWID"""
    m = re.match(r"(\s*CREATE\s+(?:TEMP\w*\s+)?TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?[^\s(]+\s*\()(.*)\)\s*;?\s*$", sql, re.I | re.S)
    if not m or "--" in sql:
        return sql
    parts, depth, quote, at = [], 0, "", 0
    body = m.group(2)
    for i, c in enumerate(body):
        if quote:
            quote = "" if c == quote else quote
        elif c in "'\"`[":
            quote = "]" if c == "[" else c
        elif c in "()":
            depth += 1 if c == "(" else -1
        elif c == "," and not depth:
            parts.append(body[at:i].strip())
            at = i + 1
    parts.append(body[at:].strip())
    for i, p in enumerate(parts):
        c = re.match(r'("[^"]+"|\w+)\s*(.*)$', p, re.S)
        if not c or c.group(1).upper() in ("PRIMARY", "UNIQUE", "CHECK", "FOREIGN", "CONSTRAINT") or r.random() < 0.5:
            continue
        name, rest = c.groups()
        if re.search(r"VECTOR|REFERENCES|AS\s*\(", rest, re.I):
            continue
        k = r.randrange(9)
        if k < 3 and not re.search(r"PRIMARY", rest, re.I):  # (another type)
            rest = re.sub(r"^(INTEGER|INT|TEXT|REAL|NUMERIC|BLOB|VARCHAR\(\d+\))\b", "", rest, flags=re.I).strip()
            rest = r.choice(["INTEGER", "TEXT", "REAL", "NUMERIC", "BLOB", "", "VARCHAR(10)", "DATETIME", "BOOLEAN"]) + " " + rest
        elif k == 3 and "COLLATE" not in rest.upper():
            rest += r.choice([" COLLATE NOCASE", " COLLATE RTRIM"])
        elif k == 4 and "UNIQUE" not in rest.upper() and "PRIMARY" not in rest.upper():
            rest += r.choice([" UNIQUE", " UNIQUE ON CONFLICT REPLACE", " UNIQUE ON CONFLICT IGNORE"])
        elif k == 5 and "DEFAULT" not in rest.upper():
            rest += r.choice([" DEFAULT 5", " DEFAULT 'none'", " NOT NULL DEFAULT 1", " NOT NULL ON CONFLICT REPLACE DEFAULT 0"])
        elif k == 6 and "CHECK" not in rest.upper():
            rest += r.choice([" CHECK (%s IS NOT 3)", " CHECK (typeof(%s) <> 'blob')", " CHECK (length(%s) < 20)"]) % name
        elif k == 7:
            rest = re.sub(r"\s*(NOT\s+NULL|UNIQUE|DEFAULT\s+('[^']*'|[-\w.]+))", "", rest, flags=re.I)
        elif k == 8 and "PRIMARY" not in sql.upper():
            rest += r.choice([" PRIMARY KEY", " PRIMARY KEY", " PRIMARY KEY DESC"])
        parts[i] = name + " " + rest.strip()
    made = m.group(1) + ", ".join(parts)
    if r.random() < 0.15:
        made += ", UNIQUE (%s)" % ", ".join(re.match(r'"[^"]+"|\w+', p).group() for p in r.sample(parts, min(2, len(parts))) if re.match(r'"[^"]+"|\w+', p))
    keyed = "PRIMARY KEY" in made.upper() and "AUTOINCREMENT" not in made.upper()
    return made + ")" + (" WITHOUT ROWID" if keyed and r.random() < 0.3 else " STRICT" if r.random() < 0.05 else "")


def around(q, n, rows, r, leave=(), ties=False):
    """statements around q, whose rows have n columns, of which some (their numbers) are named nowhere"""
    q = q.strip().rstrip(";")
    c = ["c%d" % i for i in range(1, n + 1) if i not in leave]
    if not c:
        return ["SELECT count(*) FROM (%s\n)" % q]
    names = ", ".join("c%d" % i for i in range(1, n + 1))
    star = ", ".join(c) if leave else "*"
    w = "WITH w(%s) AS (%s\n) " % (names, q)
    rows = [[v for i, v in enumerate(x, 1) if i not in leave] for x in rows]
    if r.random() < 0.3:
        w = w.replace(") AS (", ") AS %sMATERIALIZED (" % r.choice(["", "NOT "]), 1)
    a, b, d = r.choice(c), r.choice(c), r.choice(c)
    val = lambda: literal(r.choice(r.choice(rows))) if rows and r.random() < 0.9 else r.choice(["1", "'a'", "NULL", "0.5"])
    cond = lambda x: r.choice(["%s = %s" % (x, val()), "%s <> %s" % (x, val()), "%s < %s" % (x, val()), "%s >= %s" % (x, val()), "%s IS %s" % (x, val()),
                               "%s IN (%s, %s)" % (x, val(), val()), "%s NOT IN (%s, %s)" % (x, val(), val()), "%s BETWEEN %s AND %s" % (x, val(), val()),
                               "%s IS NOT NULL" % x, "%s LIKE '%%a%%'" % x, "NOT %s" % x, "%s" % x])
    everything = ", ".join(str(i) for i in range(1, len(c) + 1))
    k = r.choice([20, 21, 22]) if ties and r.random() < 0.7 else r.randrange(20)
    if k == 16 and leave:
        k = 1
    if k == 0:
        return ["SELECT count(*) FROM (%s\n)" % q]
    if k == 1:
        return [w + "SELECT " + star + " FROM w WHERE " + cond(a)]
    if k == 2:
        return [w + "SELECT %s FROM w WHERE %s %s %s" % (star, cond(a), r.choice(["AND", "OR"]), cond(b))]
    if k == 3:
        return [w + "SELECT %s, count(*), %s, %s FROM w GROUP BY %s ORDER BY 1" % (a, agg(r, b), agg(r, d), a)]
    if k == 4:
        return [w + "SELECT DISTINCT %s FROM w ORDER BY 1%s LIMIT %d" % (a, r.choice(["", " DESC", " DESC NULLS LAST"]), r.randint(1, 5))]
    if k == 5:
        return [w + "SELECT count(*), sum(x.%s), max(y.%s) FROM w x %sJOIN w y ON x.%s = y.%s" % (a, b, r.choice(["", "LEFT ", "RIGHT ", "FULL "]), a, d)]
    if k == 6:
        return [w + "SELECT %s IN (SELECT %s FROM w), EXISTS (SELECT 1 FROM w WHERE %s), (SELECT max(%s) FROM w)" % (val(), a, cond(b), d)]
    if k == 7:
        return [w + "SELECT %s FROM w %s SELECT %s FROM w WHERE %s ORDER BY %s" % (star, r.choice(["UNION", "UNION ALL", "EXCEPT", "INTERSECT"]), star, cond(a), everything)]
    if k == 8:
        return [w + "SELECT %s, %s OVER (%sORDER BY %s) FROM w ORDER BY %s" % (", ".join(c), r.choice(["row_number()", "rank()", "dense_rank()", "count(*)", "sum(%s)" % b, "lag(%s)" % b, "first_value(%s)" % b, "ntile(3)"]),
                                                                    r.choice(["", "PARTITION BY %s " % d]), ", ".join(c), everything)]
    if k == 9:
        return ["CREATE TEMP TABLE zz_t AS %s" % q, "SELECT %s FROM zz_t WHERE rowid <= 5" % star if not leave else "SELECT count(*) FROM zz_t", "SELECT count(*) FROM zz_t", "DROP TABLE zz_t"]
    if k == 10:
        return ["CREATE VIEW zz_v(%s) AS %s" % (names, q), "SELECT %s, %s FROM zz_v WHERE %s" % (a, b, cond(d)), "SELECT %s FROM zz_v" % agg(r, a), "DROP VIEW zz_v"]
    if k == 11:
        return [w + "SELECT %s FROM w" % ", ".join(r.choice(FUNCS).replace("%s", r.choice(c)).replace("%%", "%") for _ in range(4))]
    if k == 12:
        return [w + "SELECT %s FROM w ORDER BY %s%s, %s LIMIT %d OFFSET %d" % (star, r.choice(c), r.choice(["", " DESC"]), everything, r.randint(1, 9), r.randint(0, 3))]
    if k == 13:
        return [w + "SELECT %s, %s FROM w HAVING count(*) > 0" % (agg(r, a), agg(r, b)) if r.random() < 0.2 else w + "SELECT %s, %s, %s FROM w" % (agg(r, a), agg(r, b), agg(r, d))]
    if k == 14:
        return [w + "SELECT %s < %s, %s = %s, %s IS %s, %s || %s FROM w" % (a, b, b, d, a, d, a, d)]
    if k == 15:
        return [w + "SELECT x.%s, (SELECT count(*) FROM w y WHERE y.%s %s x.%s) FROM w x" % (a, b, r.choice(["=", "<", "IS", ">="]), d)]
    if k == 16:
        return ["CREATE TEMP TABLE zz_u (%s)" % ", ".join("%s %s" % (x, r.choice(["", "INTEGER", "TEXT", "REAL", "NUMERIC", "BLOB", "TEXT COLLATE NOCASE"])) for x in c),
                "INSERT INTO zz_u %s" % q, "SELECT * FROM zz_u ORDER BY %s" % everything, "UPDATE zz_u SET %s = %s WHERE %s" % (a, b, cond(d)),
                "SELECT %s FROM zz_u WHERE %s" % (r.choice(FUNCS).replace("%s", a).replace("%%", "%"), cond(a)), "DELETE FROM zz_u WHERE %s" % cond(b), "SELECT count(*), max(%s) FROM zz_u" % a, "DROP TABLE zz_u"]
    if k == 17:
        return [w + "SELECT CASE WHEN %s THEN %s WHEN %s THEN 'b' ELSE %s END, count(*) FROM w GROUP BY 1" % (cond(a), b, cond(b), d)]
    if k == 19:  # (SQLite takes the LIMIT out to the query that sorts, sometimes)
        if re.search(r"\b(LIMIT|ORDER\s+BY)\b", q, re.I) or leave:
            return ["SELECT count(*) FROM (%s\n)" % q]
        lim = "%s\nLIMIT %d" % (q, r.randint(1, 9))
        w = "WITH w(%s) AS (%s) " % (names, lim)
        order = "%s%s, %s" % (r.choice(c), r.choice(["", " DESC"]), everything)
        return [r.choice(["SELECT * FROM (%s) ORDER BY %s" % (lim, everything), w + "SELECT * FROM w ORDER BY " + order, w + "SELECT * FROM w ORDER BY %s LIMIT 4" % order,
                          w + "SELECT %s, row_number() OVER (ORDER BY %s) FROM w" % (star, ", ".join(c)), w + "SELECT %s FROM (SELECT * FROM w) ORDER BY %s" % (a, a),
                          w + "SELECT count(*), max(%s) FROM w" % a, w + "SELECT DISTINCT %s FROM w ORDER BY 1" % a])]
    if k == 20:  # (equal ones in the order they have in SQLite)
        return [w + "SELECT %s FROM w ORDER BY %s%s%s" % (star, r.choice(c), r.choice(["", " DESC"]), r.choice(["", " LIMIT %d" % r.randint(1, 9)]))]
    if k == 21:
        return [w + "SELECT x.%s, y.%s FROM w x JOIN w y ON x.%s = y.%s ORDER BY x.%s%s%s" % (a, b, a, d, r.choice(c), r.choice(["", " DESC"]), r.choice(["", " LIMIT %d" % r.randint(1, 9)]))]
    if k == 22:
        return [w + "SELECT %s, count(*) FROM w GROUP BY %s ORDER BY 2%s, 1 LIMIT %d" % (a, a, r.choice(["", " DESC"]), r.randint(1, 9)), w + "SELECT %s, %s FROM w GROUP BY %s ORDER BY 2%s" % (a, agg(r, b), a, r.choice(["", " DESC"]))]
    return [w + "SELECT json_group_array(%s), json_group_object(%s, %s) FROM w" % (a, "coalesce(%s, 'x')" % b, d)]


def agg(r, x):
    f = r.choice(AGGS)
    return f % ((x,) * f.count("%s"))


def ask(db, st, steps):
    steps[0] = 0
    try:
        cur = db.execute(st)
        return True, [[norm_sqlite(v) for v in row] for row in cur.fetchall()], len(cur.description or []), ""
    except (sqlite3.Error, OverflowError, ValueError) as e:
        return False, None, 0, str(e)


def digits(rows):
    """rows with the reals within texts to 13 digits (JSON has 15 in SQLite 3.45, 17 in 3.55)"""
    cut = lambda m: "%.13g" % float(m.group())
    return [[re.sub(r"-?\d+\.\d{8,}", cut, v) if isinstance(v, str) else v for v in row] for row in rows]


def run(binp, stmts, path):
    text = [s.rstrip().rstrip(";") + ";" for s in stmts]
    if not path:
        parts = [text]
    else:
        parts = [text[i:i + 10] for i in range(0, len(text), 10)]
    out = []
    for p in parts:
        o = subprocess.run([binp, "--json"] + ([path] if path else []), input="\n".join(p) + "\n", capture_output=True, text=True, errors="replace", timeout=120,
                           preexec_fn=None if "check" in binp else limit_memory).stdout.strip().split("\n")
        out += [json.loads(x) for x in o if x.strip()]
    return out


def old_answers(stmts):
    """what the older SQLite says to them all"""
    if not os.path.exists(OLD):
        return [None] * len(stmts)
    p = subprocess.run([OLD, os.path.join(os.path.dirname(os.path.abspath(__file__)), "two_sqlites.py")], input=json.dumps(stmts), capture_output=True, text=True)
    return json.loads(p.stdout) if not p.returncode else [None] * len(stmts)


def kinds(rows):
    """which numbers are integers, which reals (rows_equal takes 7 and 7.0 for the same)"""
    return [[type(v) is float if isinstance(v, (int, float)) else None for v in row] for row in rows]


def same_rows(st, ref, got):
    if not re.search(r"ORDER BY(?!.*\bOVER\b)[^()]*$", st, re.I | re.S):
        ref = sorted(ref, key=testrun.sort_key)
        got = sorted(got, key=testrun.sort_key)
    return (rows_equal(ref, got) or rows_equal(digits(ref), digits(got))) and kinds(ref) == kinds(got)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=1)
    ap.add_argument("--each", type=int, default=3)
    ap.add_argument("--stages", default="1,2,4,5,6,8,13")
    ap.add_argument("--file", action="store_true")
    ap.add_argument("--ties", action="store_true")
    ap.add_argument("--tables", action="store_true")
    ap.add_argument("--keep", metavar="DIR", help="writes a script for each difference there")
    ap.add_argument("--show", type=int, default=30)
    args = ap.parse_args()
    r = random.Random(args.seed)
    files = []
    for s in args.stages.split(","):
        files += sorted(glob.glob(os.path.join(REPO, "tests", "stage" + s, "*.test")))
    total = diff = versions = 0
    for path in files:
        blocks = [b for b in testrun.parse_test_file(path) if b.kind in ("statement", "query")]
        for rnd in range(args.rounds):
            db = sqlite3.connect(":memory:", isolation_level=None, cached_statements=0)
            db.text_factory = lambda b: b.decode("utf-8", "replace")
            steps = [0]

            def budget():
                steps[0] += 1
                return 1 if steps[0] > 5000 else 0
            db.set_progress_handler(budget, 1000)
            stmts, refs = [], []
            for b in blocks:
                sql = mutate(b.sql, r, 0.1, 0.03).replace("9223372036854775807", "100007" if "fts" in path else "9223372036854775807") if rnd else b.sql  # (else: rowids at random after it)
                if args.file and re.match(r"\s*(BEGIN|SAVEPOINT|PRAGMA|CREATE\s+TEMP)", sql, re.I):
                    break
                if args.tables and re.match(r"\s*CREATE", sql, re.I):
                    other = other_table(sql, r)
                    ok, rows, n, err = ask(db, other, steps)
                    if ok:
                        stmts.append(other)
                        refs.append((ok, rows, err))
                        continue
                ok, rows, n, err = ask(db, sql, steps)
                if "no such function" in err or "minidb_" in sql or "no such module" in err or "interrupted" in err:
                    break  # (SQLite lacks it here)
                stmts.append(sql)
                refs.append((ok, rows, err))
                if not ok or not n or re.match(r"\s*(INSERT|UPDATE|DELETE|REPLACE|PRAGMA|EXPLAIN)", sql, re.I) or re.search(r"random|now|changes\(|current_|last_insert", sql, re.I):
                    continue
                for _ in range(args.each):
                    group = around(sql, n, rows, r, (), args.ties)
                    if (args.file and len(group) > 1) or any("\0" in st for st in group):  # (Python takes no such text)
                        continue
                    for st in group:
                        ok, got, _n, err = ask(db, st, steps)
                        if "interrupted" in err:
                            db.execute("SELECT 1")
                            continue
                        stmts.append(st)
                        refs.append((ok, got, err))
            with tempfile.TemporaryDirectory() as tmp:
                try:
                    mine = run(args.bin, stmts, tmp + "/x.db" if args.file else None)
                except (subprocess.TimeoutExpired, json.JSONDecodeError) as e:
                    print("PROBLEM", os.path.basename(path), "round", rnd, e)
                    diff += 1
                    continue
            if len(mine) != len(stmts):
                print("PROBLEM", os.path.basename(path), "round", rnd, "outputs", len(mine), "for", len(stmts))
                diff += 1
                continue
            old = None
            for at, (st, (ok, ref, err), m) in enumerate(zip(stmts, refs, mine)):
                total += 1
                got = m.get("rows")
                if bool(m.get("ok")) != ok:
                    same = False
                elif not ok:
                    same = True
                elif got is None:
                    same = ref == []
                else:
                    same = same_rows(st, ref, got)
                if not ok and ("unable to use function" in err or "null character" in err):
                    same = True  # (SQLite's own limits)
                if same:
                    continue
                old = old or old_answers(stmts)
                if old[at] is not None and (isinstance(old[at], str) if ok else not isinstance(old[at], str) or got is None):
                    versions += 1
                    continue
                if ok and old[at] is not None and not same_rows(st, ref, old[at]):
                    versions += 1
                    continue
                diff += 1
                if args.keep:
                    with open("%s/around-%s-%d-%d.sql" % (args.keep, os.path.basename(path), rnd, at), "w") as f:
                        f.write(";\n".join(s.strip().rstrip(";") for s in stmts[:at + 1] if s is st or not re.match(r"\s*(WITH w|SELECT)", s, re.I)) + ";\n")
                if diff <= args.show:
                    print("DIFF", os.path.basename(path), "|", re.sub(r"\s+", " ", st)[:600])
                    print("   sqlite", "error: " + err if not ok else json.dumps(ref[:6], ensure_ascii=False)[:300])
                    print("   minidb", json.dumps((got or [])[:6], ensure_ascii=False)[:300] if m.get("ok") else "error: " + (m.get("error") or {}).get("message", ""))
                if re.match(r"\s*(INSERT|UPDATE|DELETE|CREATE|DROP|ALTER|REPLACE)", st, re.I) and bool(m.get("ok")) != ok:
                    break  # (the tables may differ from here)
    print("%d statements, %d where the versions of SQLite part, %d differ" % (total, versions, diff))
    return 1 if diff else 0


if __name__ == "__main__":
    sys.exit(main())
