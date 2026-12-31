"""Answers of two versions of SQLite to the same statements: this Python's
sqlite3 and that of another Python (/usr/bin/python3, 3.45.1 in the
containers). SQLite changes odd cases from version to version, and the tests
come from one between them (docs/DEVELOPMENT.md, "Which SQLite"): a probe
that compares only where both agree follows no bug and no news of one."""
import json, os, sqlite3, subprocess, sys

OLD = os.environ.get("OLD_SQLITE_PYTHON", "/usr/bin/python3")


def norm(v):
    """a value as minidb's --json has it"""
    if isinstance(v, bytes): return {"blob": v.hex()}
    if isinstance(v, float):
        if v != v: return None
        if v in (float("inf"), float("-inf")): return "inf" if v > 0 else "-inf"
    return v


def ask(stmts):
    db = sqlite3.connect(":memory:", isolation_level=None, cached_statements=0)
    db.text_factory = lambda b: b.decode("utf-8", "replace")
    out = []
    for s in stmts:
        try: out.append([[norm(v) for v in row] for row in db.execute(s).fetchall()])
        except (sqlite3.Error, OverflowError) as e: out.append("error: " + str(e))
    return out


def older(stmts):
    """the older version's answers alone (None: there is none)"""
    if not os.path.exists(OLD): return None
    r = subprocess.run([OLD, os.path.abspath(__file__)], input=json.dumps(stmts), capture_output=True, text=True)
    if r.returncode: sys.exit("two_sqlites.py under %s: %s" % (OLD, r.stderr[-300:]))
    return json.loads(r.stdout)


def both(stmts):
    """[(new, old), …]: rows as lists, or "error: …" """
    new = ask(stmts)
    return list(zip(new, older(stmts) or new))


def alike(v):
    """a value to compare: infinities and -0.0 as minidb writes them"""
    if isinstance(v, float):
        if v in (float("inf"), float("-inf")): return "inf" if v > 0 else "-inf"
        return v or 0.0
    return v


def compare(binary, stmts, skip=None, show=12, whole=False, order=None):
    """Runs the statements in minidb and in both; a row that is the same in both
    versions has to be the same here (an error: some error). skip(statement,
    answer): not compared. whole: only answers that are the same in all rows (in
others the order of the rows may differ, too). Prints the first differences and a summary, and
    returns their number. order: a list that gets the statements without ORDER BY whose
    rows are the right ones, but in another order (or others, of a LIMIT); they do not count as differences then."""
    out = subprocess.run([binary, "--json"], input="".join(s + ";\n" for s in stmts).encode("utf-8", "surrogatepass"), capture_output=True).stdout.decode("utf-8", "replace").splitlines()
    if len(out) != len(stmts): sys.exit("%d answers to %d statements" % (len(out), len(stmts)))
    total = same = bad = shown = 0
    for s, line, (new, old) in zip(stmts, out, both(stmts)):
        d = json.loads(line)
        got = d["rows"] if d.get("ok") and "rows" in d else [] if d["ok"] else "error: " + d["error"]["message"]
        if any(isinstance(a, str) for a in (new, old, got)) or len({len(new), len(old), len(got)}) > 1:
            answers = [["error" if isinstance(a, str) else a for a in (new, old, got)]]
        else:
            answers = list(zip(new, old, got))
        if whole and any(json.dumps(a) != json.dumps(b) for a, b, _ in answers): continue
        said = False
        if order is not None and isinstance(got, list) and new == old and isinstance(new, list) and len(got) == len(new) and "ORDER BY" not in s:
            rows = [[json.dumps([alike(v) for v in x]) for x in y] for y in (new, got)]
            if rows[0] != rows[1] and ("LIMIT" in s or sorted(rows[0]) == sorted(rows[1])):
                order.append((s, rows[0][:3], rows[1][:3]))
                continue
        for a, b, g in answers:
            total += 1
            a, b, g = (json.dumps([alike(v) for v in x] if isinstance(x, list) else x) for x in (a, b, g))
            if a != b or (skip and skip(s, new)): continue
            same += 1
            if a == g: continue
            bad += 1
            shown += not said
            if not said and shown <= show: print("%s\n   sqlite3 %s\n   minidb  %s" % (s[:600], (new if isinstance(new, str) else a)[:400], (got if isinstance(got, str) else g)[:400]))
            said = True
    print("%d answers, %d of them the same in both versions, %d differ" % (total, same, bad))
    return bad


if __name__ == "__main__":
    json.dump(ask(json.load(sys.stdin)), sys.stdout)
