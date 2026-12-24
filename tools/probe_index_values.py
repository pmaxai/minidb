#!/usr/bin/env python3
"""Indexes that need values of their own (xvals.c): on expressions, with
NOCASE or RTRIM, partial ones. Random tables with some of them, queries whose
conditions, ORDER BY, min and max name the same expressions (and some that
nearly do), changes, transactions and savepoints rolled back in between;
every answer compared with sqlite3's. Rows without a full order are compared
sorted, with a LIMIT by their ORDER BY terms.

usage: tools/probe_index_values.py [--bin B] [--seed S] [--rounds N] [--rows N] [--show N] [--order] [--file] [--script FILE]"""
import argparse, json, os, random, re, sqlite3, subprocess, tempfile

ITEMS = ["lower(b)", "upper(b)", "a % 5", "a + d", "json_extract(j, '$.k')", "j ->> '$.k'", "j -> '$.k'", "b COLLATE NOCASE", "b COLLATE RTRIM", "e",
         "e COLLATE BINARY", "abs(d)", "length(b)", "coalesce(a, 0)", "CAST(b AS INTEGER)", "substr(b, 1, 3)", "b || a", "a", "b", "d", "c",
         "f", "f COLLATE NOCASE", "c IS NULL", "round(c)", "-a"]
CONDS = ["a IS NOT NULL", "a = 3", "d > 50000", "b IS NULL", "a = 3 OR a = 4", "a IN (1, 2)", "c IS NOT NULL AND a > 2", "e = 'x'", "lower(b) = 'x'",
         "b IS NOT NULL", "json_extract(j, '$.k') IS NOT NULL", "a BETWEEN 2 AND 4", "e LIKE 'x%'", "a > 1", "f IS NOT NULL"]
TEXTS = ["x", "X", "y", "Y ", "y  ", "zz", "Zz", "abcdefgh", "ABCDEFGH", "Abcdefghi", "7", "7a", "", " ", "\u00e9", "\u00c9", "x "]


def text(r, few):
    return "'%s'" % (r.choice(TEXTS) if r.random() < 0.6 else r.choice(["k", "K", "Key"]) + str(r.randint(0, few)) + r.choice(["", "", " "]))


def column(r, c, few):
    if r.random() < 0.08:
        return "NULL"
    if c == "a":
        return str(r.randint(0, few))
    if c in "bef":
        return text(r, few)
    if c == "c":
        return r.choice(["%.1f" % (r.randint(0, 40) / 10), str(r.randint(0, 9)), "'t'"])
    if c == "j":
        return "'%s'" % json.dumps({"k": r.choice([r.randint(0, few), str(r.randint(0, few)), "x", None, [1], 1.5]), "z": r.randint(0, 3)}) if r.random() < 0.95 else "'{}'"
    return str(r.randint(-100000, 100000))


def near(r, item, few):
    """A value that comparisons with item may meet."""
    if r.random() < 0.05:
        return "NULL"
    if "(b)" in item and "length" not in item or item[0] in "bef" or "substr" in item:
        v = text(r, few)
        return v if item[0] not in "lu" or r.random() < 0.2 else (v.lower() if item[0] == "l" else v.upper())
    if "j" in item:
        return r.choice([str(r.randint(0, few)), "'%d'" % r.randint(0, few), "'x'", "'\"x\"'", "1.5"])
    if "d" in item:
        return str(r.randint(-100000, 100000))
    if item == "c IS NULL":
        return r.choice("01")
    return r.choice([str(r.randint(-3, few)), "%.1f" % (r.randint(0, 40) / 10), "'%d'" % r.randint(0, few)] + ["'t'"] * (item == "c"))


def term(r, item, few, p="", outer=None):
    for c in "abcdefj":
        if p:
            item = " ".join(item.replace("(", "( ").split(" "))
    it = qualify(item, p)
    if r.random() < 0.12 and item[0] in "bef(lus":
        return "%s %s '%s'%s" % (it, r.choice(["LIKE", "LIKE", "LIKE", "GLOB"]), r.choice(["x%", "X%", "k1%", "K%", "abc%", "ABC_e%", "7%", "%", "x*", "K1*", "y %", "zz", "a\\_%", "\u00e9%"]), "")
    k = r.random()
    other = lambda: "%s.%s" % (outer, r.choice("abcde")) if outer and r.random() < 0.6 else near(r, item, few)
    if r.random() < 0.1 and item in ("b", "e", "f"):
        it += r.choice([" COLLATE NOCASE", " COLLATE BINARY", " COLLATE RTRIM"])
    if k < 0.5:
        return "%s = %s" % ((it, other()) if r.random() < 0.9 else (other(), it))
    if k < 0.62:
        return "%s IN (%s)" % (it, ", ".join(near(r, item, few) for _ in range(r.randint(1, 4))))
    if k < 0.68:
        return "%s IS %s" % (it, r.choice(["NULL", "NOT NULL", other()]))
    if k < 0.76:
        return "%s BETWEEN %s AND %s" % (it, other(), other())
    return "%s %s %s" % (it, r.choice(["<", "<=", ">", ">="]), other())


def qualify(s, p):
    """The column names in s with prefix p."""
    out, i, quoted = "", 0, False
    while i < len(s):
        ch = s[i]
        if ch == "'":
            quoted = not quoted
        alone = ch in "abcdefj" and not quoted and (i == 0 or not (s[i - 1].isalnum() or s[i - 1] in "_.$")) and (i + 1 == len(s) or not (s[i + 1].isalnum() or s[i + 1] in "_("))
        out += p + ch if alone else ch
        i += 1
    return out


def where(r, few, idx, p="", outer=None):
    """Conditions on the items of one index (and its WHERE), and others."""
    items, cond = r.choice(idx)
    ts = [term(r, i, few, p, outer) for i in items[: r.choice([1, 1, 2, 3])]]
    if cond and r.random() < 0.85:
        ts.append(qualify(cond, p) if " OR " not in cond else "(%s)" % qualify(cond, p))
    if r.random() < 0.3:
        ts.append(term(r, r.choice(ITEMS), few, p, outer))
    if cond and r.random() < 0.2:
        ts = ts[len(items[:3]):] or ts
    r.shuffle(ts)
    return " AND ".join(ts)


def query(r, few, idx, rows):
    k = r.random()
    if k < 0.35:
        return "SELECT id, a, b, e FROM t WHERE " + where(r, few, idx), None
    if k < 0.65:
        items, cond = r.choice(idx)
        by = list(items[r.choice([0, 0, 0, 1]):][: r.choice([1, 2, 3])]) or [items[0]]
        if r.random() < 0.3:
            by.append("id")
        desc = " DESC" if r.random() < 0.5 else ""
        w = " WHERE " + (cond if cond and r.random() < 0.4 else where(r, few, idx)) if r.random() < 0.85 else ""
        lim = " LIMIT %d" % r.choice([1, 3, 10, 50]) if r.random() < 0.8 else ""
        shown = [b.replace(" COLLATE NOCASE", "").replace(" COLLATE RTRIM", "").replace(" COLLATE BINARY", "") for b in by]
        # (texts that are equal under the collation come in any order: shown as it sees them)
        shown = ["lower(%s)" % s if "NOCASE" in b or s == "e" and "BINARY" not in b and "COLLATE" not in b else "rtrim(%s, ' ')" % s if "RTRIM" in b or s == "f" and "COLLATE" not in b else s for s, b in zip(shown, by)]
        return "SELECT id, %s FROM t%s ORDER BY %s%s" % (", ".join(shown), w, ", ".join(b + desc for b in by), lim), [i + 1 for i in range(len(by))]
    if k < 0.75:
        it = r.choice(r.choice(idx)[0])
        f = r.choice(["count(*)", "count(*), sum(d)", "typeof(max(%s))" % it, "min(%s)" % it, "max(%s)" % it])
        if "COLLATE" in it or it in "ef":
            f = "count(*)"
        return "SELECT %s FROM t%s" % (f, " WHERE " + where(r, few, idx) if r.random() < 0.8 else ""), None
    if k < 0.87:
        return "SELECT o.id, (SELECT %s FROM t x WHERE %s) FROM s o" % (r.choice(["count(*)", "max(x.d)", "min(x.id)"]), where(r, few, idx, "x.", "o")), None
    if k < 0.9:
        return "SELECT o.id FROM s o WHERE EXISTS (SELECT 1 FROM t x WHERE %s)" % where(r, few, idx, "x.", "o"), None
    what, end = r.choice([("o.id, x.id", ""), ("o.id, count(x.id)", " GROUP BY o.id"), ("count(*)", "")])
    return "SELECT %s FROM s o %s t x ON %s%s" % (what, r.choice(["JOIN", "JOIN", "LEFT JOIN"]), where(r, few, idx, "x.", "o"), end), None


def change(r, few, idx, ids, state):
    k = r.random()
    if k < 0.12 and not state["never"]:
        if not state["in"]:
            state["in"] = True
            return "BEGIN"
        state["in"] = False
        return r.choice(["COMMIT", "ROLLBACK", "ROLLBACK"])
    if k < 0.17 and state["in"]:
        return r.choice(["SAVEPOINT p", "SAVEPOINT p"])
    if k < 0.4:
        rows = ["(%d, %s)" % (next(ids) if r.random() < 0.9 else r.randint(1, 300), ", ".join(column(r, c, few) for c in "abcdefj")) for _ in range(r.choice([1, 1, 5, 60]))]
        return "INSERT %sINTO t VALUES " % r.choice(["OR IGNORE ", "OR IGNORE ", ""]) + ", ".join(rows)
    if k < 0.65:
        c = r.choice("abcdefj")
        return "UPDATE t SET %s = %s WHERE %s" % (c, column(r, c, few), r.choice(["id = %d" % r.randint(1, 400), where(r, few, idx)] if not state["unique"] else ["id = %d" % r.randint(1, 400)]))
    if k < 0.7:
        return "UPDATE t SET id = id + 100000 WHERE id = %d" % r.randint(1, 400)
    if k < 0.75:
        return "REPLACE INTO t VALUES (%d, %s)" % (r.randint(1, 400), ", ".join(column(r, c, few) for c in "abcdefj"))
    if k < 0.9:
        return "DELETE FROM t WHERE id = %d" % r.randint(1, 400)
    return "DELETE FROM t WHERE %s AND id %% 7 = 1" % where(r, few, idx)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=60)
    ap.add_argument("--rows", type=int, default=0)
    ap.add_argument("--show", type=int, default=5)
    ap.add_argument("--order", action="store_true", help="also count the queries that leave the order open and give sqlite3's")
    ap.add_argument("--file", action="store_true", help="in a file, with a new process every few statements")
    ap.add_argument("--script", help="write the statements up to the first difference here")
    a = ap.parse_args()
    n = bad = free = same = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        rows = a.rows or r.choice([30, 300, 300, 5000])
        few = r.choice([3, 10, 60])
        ids = iter(range(rows + 1, 10 ** 9))
        cols = "id INTEGER PRIMARY KEY, a INT, b TEXT, c REAL, d, e TEXT COLLATE NOCASE, f TEXT COLLATE RTRIM, j TEXT"
        setup = ["CREATE TABLE t (%s)" % cols, "CREATE TABLE s (%s)" % cols]
        for i in range(0, rows, 500):
            setup.append("INSERT INTO t VALUES " + ", ".join("(%d, %s)" % (j + 1, ", ".join(column(r, c, few) for c in "abcdefj")) for j in range(i, min(i + 500, rows))))
        setup.append("INSERT INTO s VALUES " + ", ".join("(%d, %s)" % (j, ", ".join(column(r, c, few) for c in "abcdefj")) for j in range(12)))
        idx = []
        for i in range(r.randint(1, 5)):
            items = r.sample(ITEMS, r.choice([1, 1, 2, 2, 3]))
            cond = r.choice(CONDS) if r.random() < 0.45 else None
            idx.append((items, cond))
            unique = rows <= 300 and r.random() < 0.25  # (if the rows hold)
            setup.append("CREATE %sINDEX i%d ON t(%s)%s" % ("UNIQUE " if unique else "", i, ", ".join(items), " WHERE " + cond if cond else ""))
        if r.random() < 0.3:
            setup.append("CREATE UNIQUE INDEX u ON t(%s)%s" % (r.choice(["a + d, b COLLATE NOCASE", "d, e", "abs(d), lower(b)", "e, a + d"]), r.choice(["", " WHERE a > 1", " WHERE f IS NOT NULL"])))
        script, state = [], {"in": False, "never": a.file, "unique": any("UNIQUE" in x for x in setup)}
        for _ in range(12):
            for _ in range(4):
                q = query(r, few, idx, rows)
                script += [q] * (r.choice([1, 2, 3]))
            if r.random() < 0.8:
                script.append((change(r, few, idx, ids, state), False))
        db = sqlite3.connect(":memory:", isolation_level=None)
        kept = []
        for s in setup:
            try:
                db.execute(s)
                kept.append(s)
            except sqlite3.Error as e:
                if "UNIQUE" not in s:
                    print("seed %d: %s: %s" % (seed, s[:200], e))
        if a.file:  # (every few statements by a new process, which finds the table and its indexes in the file)
            path = tempfile.mktemp(suffix=".db")
            parts, i = [kept], 0
            while i < len(script):
                k = r.choice([1, 2, 5, 20])
                parts.append([q for q, _ in script[i : i + k]])
                i += k
            out = []
            for part in parts:
                out += subprocess.run([a.bin, "--json", path], input=";\n".join(part) + ";\n", capture_output=True, text=True).stdout.splitlines()
            for end in ("", "-lock", "-journal"):
                if os.path.exists(path + end):
                    os.unlink(path + end)
        else:
            out = subprocess.run([a.bin, "--json"], input=";\n".join(kept + [q for q, _ in script]) + ";\n", capture_output=True, text=True).stdout.splitlines()
        if len(out) != len(kept) + len(script):
            print("seed %d: %d answers for %d statements" % (seed, len(out), len(kept) + len(script)))
            bad += 1
            continue
        for q, line in zip(kept, out):
            if not json.loads(line).get("ok"):
                print("seed %d: %s: %s" % (seed, q[:200], line[:200]))
                bad += 1
        for (q, by), line in zip(script, out[len(kept):]):
            got = json.loads(line)
            try:
                want = [list(x) for x in db.execute(q)]
            except sqlite3.Error as e:
                want = str(e)
            n += 1
            if by is False or isinstance(want, str) or not got.get("ok"):
                ok = got.get("ok", False) != isinstance(want, str)
                if ok and got.get("ok") and q[0] in "IUDR" and not q.startswith("ROLL"):
                    ok = got.get("changes") == db.execute("SELECT changes()").fetchone()[0]
            elif by is None:
                if len(want) > 1:
                    free += 1
                    same += got["rows"] == want
                    if a.order and got["rows"] != want and free - same <= a.show:
                        print("seed %d (%d rows; %s):\n   %s\n   got  %s\n   want %s" % (seed, rows, "; ".join(s for s in kept if " INDEX " in s), q, [x[0] for x in got["rows"][:12]], [x[0] for x in want[:12]]))
                ok = sorted(map(repr, got["rows"])) == sorted(map(repr, want))
            else:
                keys = [[x[i] for i in by] for x in got["rows"]]
                ok = keys == [[x[i] for i in by] for x in want]
                if not ok: # (sqlite3 is wrong where IN with a collation walks an index whose order it takes for another)
                    ok = keys == [[x[i] for i in by] for x in db.execute(re.sub(r"\bFROM t\b(?! NOT)", "FROM t NOT INDEXED", q))]
            if not ok:
                bad += 1
                if a.script and bad == 1:
                    i = [x for x, _ in script].index(q)
                    open(a.script, "w").write(";\n".join(kept + [x for x, _ in script[: i + 1]]) + ";\n")
                if bad <= a.show:
                    print("seed %d (%d rows; %s):\n   %s" % (seed, rows, "; ".join(s for s in kept if " INDEX " in s), q))
                    print("   got  %s\n   want %s" % (str(got.get("rows", got))[:300], str(want)[:300]))
    if a.order:
        print("%d queries leave the order open, %d (%.1f%%) give sqlite3's" % (free, same, 100 * same / max(free, 1)))
    print("%d statements, %d differ" % (n, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
