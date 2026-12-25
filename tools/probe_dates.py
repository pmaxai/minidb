#!/usr/bin/env python3
"""Date and time functions on random time values, modifiers and formats,
right, odd and broken ones, against sqlite3, in some time zones (as constants
and over a table's column). SQLite changed many odd cases from version to
version (docs/DEVELOPMENT.md, "Which SQLite"): only what the sqlite3 modules
of this Python and of --old agree on is compared.
usage: python3 tools/probe_dates.py [--bin BIN] [--seed N] [--n N] [--old /usr/bin/python3]"""
import argparse, json, os, random, sqlite3, subprocess, sys, time

ap = argparse.ArgumentParser()
ap.add_argument("--bin", default="./minidb")
ap.add_argument("--seed", type=int, default=5)
ap.add_argument("--n", type=int, default=6000)
ap.add_argument("--old", default="/usr/bin/python3")
ap.add_argument("--answers", action="store_true", help=argparse.SUPPRESS)
opt = ap.parse_args()
r = random.Random(opt.seed)
ZONES = ["UTC", "America/New_York", "Europe/Berlin", "Asia/Kolkata", "Australia/Lord_Howe", "Pacific/Apia"]


def two(n):
    return "%02d" % n if r.random() < 0.95 else str(n)


def date():
    y = r.choice([2024, 2023, 2000, 1900, 1970, 1969, 2037, 2038, 9999, 0, 1, 1582, r.randint(0, 9999)])
    m = r.choice([1, 2, 3, 12, r.randint(1, 12), r.randint(1, 12), 13, 0]) if r.random() < 0.3 else r.randint(1, 12)
    d = r.choice([28, 29, 30, 31, 1, 0, 32]) if r.random() < 0.4 else r.randint(1, 28)
    s = "%04d-%s-%s" % (y, two(m), two(d))
    if r.random() < 0.04: s = r.choice(["-", "+", ""]) + s[r.choice([0, 1]):]
    return s


def clock():
    s = "%s:%s" % (two(r.choice([0, 23, 24, r.randint(0, 23)])), two(r.choice([0, 59, 60, r.randint(0, 59)])))
    if r.random() < 0.7:
        s += ":" + two(r.choice([0, 59, 60, r.randint(0, 59)]))
        if r.random() < 0.5: s += "." + r.choice(["5", "123", "999", "9994", "9995", "0", "", "000001", "123456789012"])
    if r.random() < 0.25: s += r.choice(["Z", "z", " Z", "+01:00", "-05:30", "+14:00", "+15:00", " +02:00", "+1:00", "-00:00", "Z ", "x"])
    return s


def number():
    k = r.random()
    if k < 0.3: return repr(round(r.uniform(-10, 5373490), r.randint(0, 6)))
    if k < 0.6: return str(r.choice([0, 1, -1, 1700000000, 86400, 2460000, 5373484, 5373485, 253402300799, 253402300800, -62167219200, -210866760000, -210866760001, r.randint(-10**11, 3 * 10**11)]))
    if k < 0.8: return repr(r.uniform(-1e9, 4e9))
    return r.choice(["1e10", "9e99", "-9e99", "9223372036854775807", "2460000.5", "0.5", "1721059.5", "1721059.4999999"])


def text(s):
    return "'" + s.replace("'", "''") + "'"


def value():
    k = r.random()
    if k < 0.3: return text(date())
    if k < 0.55: return text(date() + r.choice([" ", " ", " ", "T", "  ", "t", ""]) + clock())
    if k < 0.65: return text(clock())
    if k < 0.8: return number()
    if k < 0.88: return text(r.choice(["", " ", "", "+"]) + number() + r.choice(["", "", " ", "x"]))
    return r.choice(["NULL", "''", "'abc'", "'2024'", "'2024-01'", "X'323032342D30312D3032'", "' 2024-01-02'", "'2024-01-02 '", "'2024-1-2'", "'20240102'", "'2024-01-02x'"])


def modifier():
    k = r.random()
    if k < 0.45:
        n = r.choice(["1", "2", "12", "13", "31", "0", "1.5", "0.001", "-0.5", "100", "1000", "400", "36525", ".5", "1e2", "999999999999", "14712", "176545.9", str(r.randint(0, 5000))])
        s = r.choice(["+", "-", "", "+", "-"]) + n + r.choice([" ", " ", " ", "", "  "]) + r.choice(["day", "days", "month", "months", "year", "years", "hour", "hours", "minute", "minutes", "second", "seconds", "Day", "MONTHS", "week", "dayss", ""])
        return text(s)
    if k < 0.55: return text(r.choice(["+", "-", ""]) + clock())
    if k < 0.65: return text(r.choice(["+", "-", ""]) + "%04d-%02d-%02d" % (r.choice([0, 1, 10, 100, 9999]), r.randint(0, 13), r.randint(0, 32)) + r.choice(["", " " + clock()]))
    if k < 0.75: return text("weekday " + r.choice(["0", "1", "2", "3", "4", "5", "6", "7", "-1", "1.5", "2.0", "x", ""]))
    return text(r.choice(["start of day", "start of month", "start of year", "start of week", "end of day", "end of month", "end of year", "Start Of Month", "start of", "unixepoch", "julianday", "auto", "localtime", "utc", "subsec", "subsecond", "ceiling", "floor", "Floor", "unixepoch ", "", "start of day ", "utc", "localtime"]))


def call():
    f = r.choice(["date", "time", "datetime", "julianday", "unixepoch", "strftime", "strftime", "timediff"])
    if f == "timediff":
        return "timediff(%s, %s)" % (value(), value())
    args = [value()] + [modifier() for _ in range(r.choice([0, 0, 1, 1, 2, 3]))]
    if f == "strftime":
        fmt = "".join(r.choice(["%d", "%e", "%f", "%F", "%G", "%g", "%H", "%I", "%j", "%J", "%k", "%l", "%m", "%M", "%p", "%P", "%R", "%s", "%S", "%T", "%U", "%u", "%V", "%w", "%W", "%Y", "%%", "-", " ", "ä", "x"]) for _ in range(r.randint(0, 5)))
        if r.random() < 0.04: fmt += r.choice(["%", "%Q", "%z", "%E"])
        args.insert(0, text(fmt))
    return "%s(%s)" % (f, ", ".join(args))


def norm(v):
    return "%.13e" % (v + 0.0) if isinstance(v, float) else v


def answers(stmts):
    db, out = sqlite3.connect(":memory:"), []
    for s in stmts:
        try: out.append([[norm(v) for v in row] for row in db.execute(s).fetchall()])
        except sqlite3.Error as e: out.append("error")
    return out


if opt.answers:  # (the other Python's part)
    json.dump(answers(json.load(sys.stdin)), sys.stdout)
    sys.exit()
bad = total = same = 0
for zone in ZONES:
    os.environ["TZ"] = zone
    time.tzset()
    stmts = ["SELECT " + call() for _ in range(opt.n // len(ZONES))]
    rows = ["(%d, %s, %s)" % (i, value(), modifier()) for i in range(200)]
    first = len(stmts)
    stmts += ["CREATE TABLE t(i INTEGER PRIMARY KEY, v, m)", "INSERT INTO t VALUES " + ", ".join(rows)]
    for a in ("date", "time", "datetime", "julianday", "unixepoch"):
        stmts += ["SELECT i, %s(v), %s(v, m), %s(m) FROM t ORDER BY i" % (a, b, a) for b in ("datetime", "julianday")]
    out = subprocess.run([opt.bin, "--json"], input=("".join(s + ";\n" for s in stmts)).encode(), capture_output=True).stdout.decode().splitlines()
    if len(out) != len(stmts): sys.exit("%s: %d answers to %d statements" % (zone, len(out), len(stmts)))
    refs = answers(stmts)
    if os.path.exists(opt.old):
        old = json.loads(subprocess.run([opt.old, __file__, "--answers"], input=json.dumps(stmts), capture_output=True, text=True).stdout)
    else:
        old = refs
    for k, (s, line, ref, ref_old) in enumerate(zip(stmts, out, refs, old)):
        d = json.loads(line)
        got = [[norm(v) for v in row] for row in d.get("rows", [])] if d["ok"] else "error"
        lines = [(s, ref, ref_old, got)] if k < first or "error" in (ref, ref_old, got) else [(s + " -- " + rows[i], *x) for i, x in enumerate(zip(ref, ref_old, got))]
        for what, new, before, mine in lines:
            total += 1
            if new != before: continue
            same += 1
            if new == mine: continue
            bad += 1
            if bad <= 15: print("%s: %s\n   sqlite3 %s\n   minidb  %s" % (zone, what, str(new)[:200], str(mine)[:200]))
print("%d answers, %d of them the same in both versions, %d differ" % (total, same, bad))
sys.exit(bad > 0)
