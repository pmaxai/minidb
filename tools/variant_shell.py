#!/usr/bin/env python3
"""A stand-in for `minidb --json` that writes a probe's statements another way,
so that its queries take paths that it knows nothing of. MINIDB_VARIANT says
which (several with +, items if it is not set):

    items   every table gets an index or two on expressions, or partial ones
    views   queries read each table through a view (SELECT * FROM t)
    exprs   … that computes some of the columns (+a AS a, CASE WHEN 1 THEN b END AS b, …)
    union   … that is a UNION ALL of the two halves of the table
    stored  … whose rows have to be stored first (LIMIT -1)
    joined  … that joins the table with one of a single row
    with    … through WITH tables of the statement
    nocase  columns of type TEXT compare as COLLATE NOCASE
    desc    indexes have all their columns DESC
    extra   tables have a generated column more, and an index on it
    temp    tables are temporary ones

    MINIDB_VARIANT=exprs MINIDB_VARIANT_LOG=/tmp/log tools/probe_star_join.py --bin tools/variant_shell.py

What the probe itself says may be wrong then (rows in another order, a column
more). So the statements as they are now also run in sqlite3, and each answer
that is not the same goes to the log, as in tools/no_id_shell.py.
MINIDB_VARIANT_BIN (else MINIDB_BIN) may be another stand-in, such as
tools/cold_shell.py, which itself runs MINIDB_BIN.
"""
import json
import os
import random
import re
import sqlite3
import subprocess
import sys

from no_id_shell import ALONE, columns, compare, statements

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BIN = os.environ.get("MINIDB_VARIANT_BIN") or os.environ.get("MINIDB_BIN") or os.path.join(ROOT, "minidb")
LOG = os.environ.get("MINIDB_VARIANT_LOG")
KINDS = (os.environ.get("MINIDB_VARIANT") or "items").split("+")
CREATE = re.compile(r"\s*CREATE\s+(TEMP\s+)?TABLE\s+(?:IF NOT EXISTS\s+)?(\w+)\s*\(", re.I)
ITEMS = ["length({a})", "lower({a})", "typeof({a})", "coalesce({a}, 0)", "{a} IS NULL", "{a} || ''", "abs({a})", "{a} + {b}", "substr({a}, 1, 2), {b}", "{b}, lower({a})", "{a} % 5"]
THROUGH = {"views", "exprs", "union", "with", "stored", "joined"}
EXPRS = ["+{0} AS {0}", "coalesce({0}, NULL) AS {0}", "CASE WHEN 1 THEN {0} END AS {0}", "(SELECT {0}) AS {0}", "{0} AS {0}", "{0} COLLATE BINARY AS {0}"]
PARTS = ["({a}) WHERE {b} IS NOT NULL", "({a}) WHERE {b} > 3", "({a}, {b}) WHERE {b} < 9", "({b}) WHERE {a} IS NOT NULL", "({a}) WHERE {a} > 'c'"]
# (what may stand behind a table's name that is not an alias of it)
AFTER = "WHERE|ON|JOIN|LEFT|RIGHT|FULL|INNER|OUTER|CROSS|NATURAL|GROUP|ORDER|LIMIT|UNION|EXCEPT|INTERSECT|USING|INDEXED|NOT|HAVING|WINDOW|SET|OFFSET"
TABLE = re.compile(rf"\b(FROM|JOIN)(\s+)(\w+)\b(?!\s*[(.])(\s+(?:AS\s+\w+|(?!(?:{AFTER})\b)\w+))?", re.I)


def indexes(q, number, table, names):
    r = random.Random(re.sub(r"\s", "", q))
    out = []
    for i in range(r.choice([1, 1, 2]) if names else 0):
        a, b = r.choice(names), r.choice(names)
        on = "(%s)" % r.choice(ITEMS) if r.random() < 0.7 else r.choice(PARTS)
        out.append(f"CREATE INDEX zz{number}_{table}_{i} ON {table} {on.format(a=a, b=b)};")
    return out


def more(q, number, seen):
    """What is to come behind statement q."""
    m = CREATE.match(q)
    if not m or re.search(r"VECTOR\s*\(", q, re.I):
        return []
    table = m.group(2)
    names = [n for n in columns(q, m.end()) if re.fullmatch(r"\w+", n)]
    out = indexes(q, number, table, names) if "items" in KINDS else []
    if "extra" in KINDS and " extra_ AS " in q:
        out.append(f"CREATE INDEX ze{number}_{table} ON {table} (extra_);")
    if THROUGH & set(KINDS) and names and table not in seen:
        r = random.Random(re.sub(r"\s", "", q))
        seen[table] = "SELECT * FROM " + table
        if "exprs" in KINDS:
            seen[table] = "SELECT " + ", ".join(r.choice(["{0}", "{0}", "{0}"] + EXPRS).format(n) for n in names) + " FROM " + table
        if "union" in KINDS:
            seen[table] += f" WHERE {names[0]} % 2 = 0 UNION ALL {seen[table]} WHERE coalesce({names[0]} % 2, 1) <> 0"
        if "stored" in KINDS:
            seen[table] += " LIMIT -1"
        if "joined" in KINDS:
            out += ["CREATE TABLE IF NOT EXISTS zz_one(one_ INTEGER PRIMARY KEY);", "INSERT OR IGNORE INTO zz_one VALUES (1);"]
            seen[table] = "SELECT " + ", ".join(f"{table}.{n}" for n in names) + " FROM " + r.choice([f"{table} JOIN zz_one ON one_ = 1", f"{table} LEFT JOIN zz_one ON one_ = 1", f"zz_one JOIN {table}"])
        if "with" not in KINDS and not m.group(1):
            out.append(f"CREATE VIEW v_{table} AS {seen[table]};")
    return out


def rewrite(q, seen):
    m = CREATE.match(q)
    if m and not re.search(r"VECTOR\s*\(", q, re.I):
        names = columns(q, m.end())
        if "nocase" in KINDS:
            q = re.sub(r"\bTEXT\b(?!\s+COLLATE)", "TEXT COLLATE NOCASE", q, flags=re.I)
        if "extra" in KINDS and names:
            q = q[:m.end()] + with_extra(q[m.end():], names)
        if "temp" in KINDS and not m.group(1):
            q = re.sub(r"CREATE\s+TABLE", "CREATE TEMP TABLE", q, count=1, flags=re.I)
        return q
    if "desc" in KINDS and re.match(r"\s*CREATE\s+(UNIQUE\s+)?INDEX", q, re.I):
        return re.sub(r"(\bON\s+\w+\s*\()([\w\s,]+)\)", lambda m: m.group(1) + ", ".join(x if " " in x.strip() else x + " DESC" for x in m.group(2).split(",")) + ")", q, count=1, flags=re.I)
    if THROUGH & set(KINDS) and re.match(r"\s*(SELECT|WITH|VALUES)\b", q, re.I) and not re.search(r"\b(INSERT|UPDATE|DELETE)\b", q, re.I):
        parts = re.split(r"('(?:[^']|'')*')", q)
        for i in range(0, len(parts), 2):
            parts[i] = TABLE.sub(lambda m: f"{m.group(1)}{m.group(2)}v_{m.group(3)}{m.group(4) or ' AS ' + m.group(3)}" if m.group(3) in seen else m.group(0), parts[i])
        new = "".join(parts)
        if "with" in KINDS and new != q:
            ctes = ", ".join(f"v_{t} AS ({s})" for t, s in seen.items() if re.search(rf"\bv_{t}\b", new))
            m = re.match(r"\s*WITH\s+(RECURSIVE\s+)?", new, re.I)
            new = f"WITH {m.group(1) or ''}{ctes}, {new[m.end():]}" if m else f"WITH {ctes} {new}"
        return new
    return q


def with_extra(rest, names):
    """The rest of a CREATE TABLE with one column more behind the others."""
    depth = 0
    for i, c in enumerate(rest):
        if c in "()":
            depth += 1 if c == "(" else -1
        if (c == "," and depth == 0 and re.match(r"\s*(PRIMARY|UNIQUE|CHECK|FOREIGN|CONSTRAINT)\b", rest[i + 1:], re.I)) or depth < 0:
            return f"{rest[:i]}, extra_ AS ({names[len(names) // 2]}) {'STORED' if len(names) % 2 else 'VIRTUAL'}{rest[i:]}"
    return rest


def main():
    files = [x for x in sys.argv[1:] if not x.startswith("-")]
    side = files[0] + ".views" if files and THROUGH & set(KINDS) else None
    seen = json.load(open(side)) if side and os.path.exists(side) else {}
    sql, own = [], []
    for i, q in enumerate(statements(sys.stdin.read())):
        q = rewrite(q, seen)
        behind = more(q, i, seen) if "--json" in sys.argv else []
        own += [False] + [True] * len(behind)
        sql += [q] + behind
    if side:
        json.dump(seen, open(side, "w"))
    p = subprocess.run([BIN, *sys.argv[1:]], input="\n".join(sql) + "\n", text=True, stdout=subprocess.PIPE)
    lines = p.stdout.splitlines()
    if len(lines) == len(sql):
        sys.stdout.write("".join(line + "\n" for line, x in zip(lines, own) if not x))
    else:
        sys.stdout.write(p.stdout)
    sys.stdout.flush()
    if LOG and not p.returncode and "--json" in sys.argv:
        lite = sqlite3.connect(files[0] + ".lite" if files else ":memory:", isolation_level=None)
        lite.execute("PRAGMA synchronous = OFF")
        with open(LOG, "a") as log:
            if len(sql) == len(lines) and not any(ALONE.search(q) for q in sql):
                compare(sql, lines, lite, log)
            elif files:
                for q in sql:
                    try:
                        lite.execute(q)
                    except (sqlite3.Error, sqlite3.Warning):
                        pass
    sys.exit(p.returncode)


if __name__ == "__main__":
    main()
