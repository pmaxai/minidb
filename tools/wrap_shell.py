#!/usr/bin/env python3
"""A stand-in for `minidb --json` that also asks what the script asks in other
places: each query again as a subquery with one of its constants taken from the
row of an outer query, below conditions, groups, joins and set operations of
its own, and as a view. Those answers are compared with sqlite3's here, and the
differences go to a file (and each with what it needs to $WRAP_LOG.….sql); the script gets the answers of its own statements,
so any probe can bring the queries:

    WRAP_LOG=/tmp/wrap.log tools/probe_mixed.py --bin tools/wrap_shell.py
    tools/wrap_all.sh [SEED]      (every probe that writes plain SQL)

MINIDB_BIN: the program (./minidb); WRAP_BIN: another stand-in that runs it, as
tools/cold_shell.py; WRAP_MORE: how many more questions per
query (3). Left out are queries that sqlite3 does not know (vectors), takes
longer than a second for or answers otherwise in the script itself (ties).
WRAP_VEC=1: with searches by vectors, for whose distances sqlite3 gets Python
functions: numbers are compared to 1e-5, minidb searches exactly.
"""
import json
import os
import random
import re
import sqlite3
import subprocess
import sys
import time
import zlib

from twist_shell import viewed
from warm_shell import CHANGE, QUERY, statements

BIN = os.environ.get("WRAP_BIN") or os.environ.get("MINIDB_BIN") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "minidb")
LOG = os.environ.get("WRAP_LOG") or "/tmp/wrap.log"
MORE = int(os.environ.get("WRAP_MORE") or 3)
CONSTANT = re.compile(r"((?:[=<>]|\bIN \(|\bBETWEEN|\bLIKE|[-+*/%,(])\s*)(\d+\.\d+|\d+|'(?:[^']|'')*')(?=\s|\)|,|$)", re.I)
# what a table is read through: queries that go into the one around them
VIEWS = ["SELECT * FROM %s", "SELECT z_.* FROM (SELECT * FROM %s) z_", "SELECT y_.* FROM %s AS x_ JOIN %s AS y_ ON y_.rowid = x_.rowid", "SELECT y_.* FROM %s AS x_, %s AS y_ WHERE y_.rowid = x_.rowid",
         "SELECT x_.* FROM %s AS x_ LEFT JOIN %s AS y_ ON y_.rowid = x_.rowid", "SELECT * FROM %s LIMIT 100000", "SELECT * FROM %s UNION ALL SELECT * FROM %s WHERE 0"]
VEC = bool(os.environ.get("WRAP_VEC"))
if VEC:
    from around_vec import ONLY_HERE, distance
    os.environ["MINIDB_VECTOR_RECALL"] = "1"
OPEN = re.compile(r"\b(LIMIT|OVER|GROUP_CONCAT|STRING_AGG|JSON_GROUP|OFFSET|RANDOM|MATCH|TOTAL|SUM|AVG)\b", re.I)  # (which rows, or their order, may be left open)
SORTED = re.compile(r"^(?!.*\b(OVER|GROUP_CONCAT|STRING_AGG|JSON_GROUP|RANDOM|MATCH)\b).*\bORDER BY\b.*\bid( DESC)? LIMIT \d+$", re.I | re.S)  # (by a key in the end)
NAMED = re.compile(r"^\s*WITH\b", re.I)


def ask(db, q, most=5000):
    until = time.time() + 1
    db.set_progress_handler(lambda: time.time() > until, 20000)
    try:
        cur = db.execute(q)
        rows = cur.fetchmany(most + 1)
        return None if len(rows) > most else ([d[0] for d in cur.description or []], rows)
    except (sqlite3.Error, sqlite3.Warning, ValueError, OverflowError):
        return None
    finally:
        db.set_progress_handler(None, 0)


def large(db):
    """A table of more rows than minidb keeps SQLite's order of equal rows for."""
    names = ask(db, "SELECT name FROM sqlite_master WHERE type = 'table' AND sql NOT LIKE '%VIRTUAL%'")
    return any((ask(db, 'SELECT count(*) > 4096 FROM "%s"' % n[0].replace('"', '""')) or (0, [[1]]))[1][0][0] for n in (names or (0, []))[1])


def plain(v):
    return v if v is None or isinstance(v, (int, float, str)) else {"$blob": v.hex()} if isinstance(v, bytes) else str(v)


def key(row):
    return [(0, "") if v is None else (1, "%.6g" % (v + 0.0)) if isinstance(v, (int, float)) else (2, json.dumps(v)) for v in row]


def tidy(v):
    """What SQLite 3.55 and older versions, and ties, tell apart: -0.0 in an
    INTEGER column, format('') as '' or NULL, reals in JSON, the order of
    group_concat."""
    if not isinstance(v, str):
        return v
    v = re.sub(r"\d+\.\d+(e[-+]?\d+)?", lambda m: "%.12g" % float(m.group()), v)
    v = re.sub(r"(?<![^\t\n])text(?![^\t\n])", "null", re.sub(r"(?<![^\t\n])integer0(?![^\t\n])", "real0", v))
    return "\n".join(sorted(v.split("\n"))) if "\n" in v else v


NUMBER = re.compile(r"(-?\d+(?:\.\d+)?(?:e[-+]?\d+)?)")


def near(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return isinstance(a, (int, float)) and isinstance(b, (int, float)) and (a == b or abs(a - b) <= (1e-5 if VEC else 1e-9) * max(abs(a), abs(b), 1 if VEC else 1e-3))
    if VEC and isinstance(a, str) and isinstance(b, str) and a != b:
        a, b = NUMBER.split(a), NUMBER.split(b)
        return len(a) == len(b) and a[::2] == b[::2] and all(abs(float(x) - float(y)) <= 2e-4 * max(1, abs(float(x))) for x, y in zip(a[1::2], b[1::2]))
    return type(a) is type(b) and a == b


def equal(a, b):
    if len(a) != len(b):
        return False
    return all(len(x) == len(y) and all(map(near, x, y)) for x, y in zip(sorted(a, key=key), sorted(b, key=key)))


def literal(v):
    if v is None:
        return "NULL"
    if isinstance(v, bytes):
        return "x'%s'" % v.hex()
    if VEC and isinstance(v, float) and v != round(v, 3):
        return "%.3f37" % v  # (its last digits are not the same here and there)
    return repr(v) if isinstance(v, (int, float)) and abs(v) < 1e300 else "'%s'" % str(v).replace("'", "''").replace("\0", "")


def inside(r, q, n):
    """q once per row of an outer query that brings one of its constants:
    the text, and whether only the rows with the constant itself are sure."""
    at = [m for m in CONSTANT.finditer(q) if not re.search(r"\b(ORDER|GROUP) BY[^()]*$|\b(LIMIT|OFFSET)\s*$", q[:m.end(1)], re.I) and
          not re.match(r"\s+(PRECEDING|FOLLOWING)", q[m.end(2):], re.I) and (not re.match(r"'(\[|\{|.*%[^'%]*[a-z])", m.group(2)) or (VEC and re.search(r"vec_distance_\w+\([^()]*$", q[:m.start(2)])))]  # (JSON, formats: other errors)
    if not at:
        return None
    m = r.choice(at)
    v = m.group(2)
    near_by = json.dumps(json.loads(v.strip("'"))[::-1]).join("''") if v.startswith("'[") else "'%s'" % v.strip("'").swapcase() if v[0] == "'" else str(int(float(v)) + r.choice([-1, 1, 2]))
    vals = r.choice([[v, v], [v, near_by, v], [near_by, v, near_by, v], [v, "NULL", near_by], [near_by, "NULL", v]])
    own = q[:m.start(2)] + r.choice(["o_.v", "o_.v", "+o_.v", "o_.w"]) + q[m.end(2):]
    names = ["c%d_" % i for i in range(n)]
    form = r.random()
    if form < 0.4:
        one = "(WITH z_(%s) AS (%s) SELECT count(*) || ':' || count(c0_) FROM z_)" % (", ".join(names), own)
    elif form < 0.8 or n > 1:
        one = "(WITH z_(%s) AS (%s) SELECT group_concat(%s, char(10)) FROM z_)" % (", ".join(names), own, " || char(9) || ".join("coalesce(typeof(%s) || CASE typeof(%s) WHEN 'real' THEN round(%s, 4) WHEN 'blob' THEN hex(%s) ELSE %s END, 'null')" % (c, c, c, c, c) for c in names))
    elif form < 0.9:
        one = "EXISTS (%s)" % own
    else:
        one = "%s IN (%s)" % (near_by if r.random() < 0.3 else v, own)
    outer = " UNION ALL ".join("SELECT %d AS i, %s AS v, %s AS w" % (i, x, x) for i, x in enumerate(vals))
    return "SELECT o_.i, o_.v IS %s, %s FROM (%s) o_%s" % (v, one, outer, r.choice(["", "", " ORDER BY o_.i DESC", " WHERE o_.i >= 0"]))


def through(r, db, q):
    """q with its tables read through subqueries, or None."""
    names = ask(db, "SELECT lower(name) FROM sqlite_master WHERE type = 'table' AND sql NOT LIKE '%VIRTUAL%'")
    own = viewed(q, {n[0] for n in names[1]} if names else set(), lambda t: r.choice(VIEWS).replace("%s", t))
    return own if own != q else None


def around(r, q, names, rows, i):
    """q below another query, or None."""
    n = len(names)
    cols = ["c%d_" % k for k in range(n)]
    a, b = r.choice(cols), r.choice(cols)
    k = cols.index(a)
    v = literal(r.choice(rows)[k]) if rows else "1"
    cond = r.choice(["%s = %s", "%s = %s", "%s >= %s", "%s < %s", "%s IS %s", "%s IN (%s, 3)", "%s <> %s", "%s BETWEEN %s AND 50", "coalesce(%s, 1) = %s"]) % (a, v)
    if r.random() < 0.25:
        cond += r.choice([" AND ", " OR "]) + "%s %s" % (b, r.choice(["IS NOT NULL", "IS NULL", "> 2", "< 'm'"]))
    z = "z_(%s) AS (%s)" % (", ".join(cols), q)
    form = r.randrange(9)
    if form <= 1:
        return ["WITH %s SELECT * FROM z_ WHERE %s" % (z, cond)]
    if form == 2:
        return ["WITH %s SELECT %s, count(*), max(%s) FROM z_ WHERE %s GROUP BY %s" % (z, a, b, cond, a)]
    if form == 3 and len(rows) < 500:
        return ["WITH %s SELECT count(*), count(y.%s) FROM z_ x %sJOIN z_ y ON x.%s = y.%s WHERE x.%s" % (z, b, r.choice(["", "LEFT "]), a, r.choice([a, b]), cond.replace("coalesce(", "", 1).replace(", 1)", "", 1) if cond.startswith("coalesce") else cond)]
    if form == 4:
        return ["WITH %s SELECT %s, %s FROM z_ %s SELECT %s, %s FROM z_ WHERE %s" % (z, a, b, r.choice(["EXCEPT", "INTERSECT", "UNION ALL", "UNION"]), a, b, cond)]
    if form == 5:
        return ["WITH %s SELECT DISTINCT %s FROM z_ WHERE %s ORDER BY 1 LIMIT 7" % (z, a, cond)]
    if form == 6:
        return ["WITH %s SELECT %s FROM z_ WHERE %s ORDER BY %s LIMIT 5" % (z, ", ".join("quote(%s)" % c for c in cols), cond, ", ".join("quote(%s)%s" % (c, r.choice(["", " DESC"])) for c in r.sample(cols, n)))]
    if form == 7:
        return ["CREATE %sVIEW wrap_%d_ (%s) AS %s" % ("" if os.environ.get("WRAP_BIN") else "TEMP ", i, ", ".join(cols), q), "SELECT * FROM wrap_%d_ x WHERE %s" % (i, cond), "DROP VIEW wrap_%d_" % i]
    return ["SELECT x.%s, (WITH %s SELECT count(*) FROM z_ WHERE %s = x.%s) FROM (SELECT DISTINCT %s FROM (WITH %s SELECT * FROM z_) ORDER BY 1 LIMIT 5) x ORDER BY 1" % (a, z, b, a, a, z)] if len(rows) < 500 and not NAMED.match(q) else None


def main():
    sys.stdin.reconfigure(errors="surrogateescape")
    sys.stdout.reconfigure(errors="surrogateescape")
    if sys.argv[1:] != ["--json"]:
        os.execv(BIN, [BIN] + sys.argv[1:])
    sql = sys.stdin.read()
    run = lambda s: subprocess.run([BIN, "--json"], input=s, capture_output=True, text=True, errors="surrogateescape")
    first = run(sql)
    sys.stdout.write(first.stdout)
    sys.stdout.flush()
    parts, rest = statements(sql)
    lines = first.stdout.splitlines()
    if len(lines) != len(parts):
        sys.exit(first.returncode)
    db = sqlite3.connect(":memory:", isolation_level=None)
    if VEC:
        db.create_function("vec_distance_cosine", 2, distance(True), deterministic=True)
        db.create_function("vec_distance_l2", 2, distance(False), deterministic=True)
    script, checks, lost, many = [], [], False, None
    for s, line in zip(parts, lines):
        script.append(s)
        checks.append(None)
        if not QUERY.match(s) or CHANGE.match(s) and not NAMED.match(s):
            many = None
            if VEC and ONLY_HERE.match(s):
                continue
            try:
                db.execute(s).fetchmany(1)
            except (sqlite3.Error, sqlite3.Warning, ValueError):
                lost = lost or line.startswith('{"ok": true')  # (a branch, say: the tables differ from here on)
            continue
        if lost:
            continue
        q = s.strip().rstrip(";").strip()
        if "--" in q or re.search(r"\b(INSERT|UPDATE|DELETE|EMBED%s)\b" % ("" if VEC else r"|VEC_\w+"), q, re.I):
            if NAMED.match(q):
                ask(db, q)
            continue
        want, got = ask(db, q), json.loads(line)
        if not want or not got["ok"] or not want[0] or len(want[0]) > 12 or not equal([[plain(v) for v in x] for x in want[1]], got["rows"]):
            continue
        if OPEN.search(q) and many is None:
            many = large(db)
        if OPEN.search(q) and many:
            continue
        r = random.Random(zlib.crc32(q.encode(errors="replace")))
        loose = bool(OPEN.search(q))
        for i in range(MORE):
            it, own = inside(r, q, len(want[0])) if r.random() < 0.4 else None, None
            if not it and (not loose or SORTED.search(q)) and r.random() < 0.4:
                own = through(r, db, q)
            more = [it] if it else [own] if own else around(r, q, want[0], want[1], len(script))
            if not more:
                continue
            for m in more:
                w = ask(db, m) if QUERY.match(m) else db.execute(m) and None
                if not w and own:
                    continue
                script.append(m + ";")
                checks.append((q, m, it is not None, loose, [[plain(v) for v in x] for x in w[1]]) if w else None)
    out = run("\n".join(script) + rest).stdout.splitlines()
    bad = []
    if len(out) != len(script):
        name = "%s.%08x.sql" % (LOG, zlib.crc32(script[-1].encode(errors="replace")))
        with open(name, "w", errors="surrogateescape") as f:
            f.write("\n".join(s.strip() for s in script) + "\n")
        bad.append("%s: %d answers to %d statements: %s" % (name, len(out), len(script), script[len(out)] if len(out) < len(script) else ""))
    asked = 0
    for at, (c, line) in enumerate(zip(checks, out)):
        if not c:
            continue
        q, m, corr, loose, want = c
        asked += 1
        got = json.loads(line)
        rows = got.get("rows") if got["ok"] else None
        want, rows = [x if x is None else [[tidy(v) for v in y] for y in x if not corr or y[1] == 1 or not loose] for x in (want, rows)]
        if rows and re.search(r"FROM z_ (EXCEPT|INTERSECT|UNION) |FROM \(SELECT DISTINCT c", m):  # (which of 'a' and 'A' stays is left open)
            want, rows = [[[v.rstrip().lower() if isinstance(v, str) else v for v in x] for x in y] for y in (want, rows)]
        if rows is None or not equal(want, rows):
            name = "%s.%08x.sql" % (LOG, zlib.crc32(m.encode(errors="replace")))
            with open(name, "w", errors="surrogateescape") as f:  # (to run it again)
                f.write("\n".join(s.strip() for s in script[:at]) + "\n" + m + ";\n")
            bad.append("%s: %s;\n   got  %s\n   want %s" % (name, m, str(got.get("rows", got))[:400], str(want)[:400]))
    if bad:
        with open(LOG, "a") as f:
            f.write("".join("DIFF %s\n" % b for b in bad))
    with open(LOG + ".n", "a") as f:
        f.write("%d %d\n" % (asked, len(bad)))
    sys.exit(first.returncode)


if __name__ == "__main__":
    main()
