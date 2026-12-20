#!/usr/bin/env python3
"""Differential test of the date and time functions against Python's
sqlite3 (SPEC hard rule 2): random time values (ISO texts, julian days,
unix times, broken ones) with random modifiers, through date, time,
datetime, julianday, unixepoch, strftime and timediff. 'now' and
localtime are left out (they differ by machine and moment).

usage: tools/datediff.py [--bin ./minidb] [--n 3000] [--seed 1]
"""
import argparse
import json
import random
import sqlite3
import subprocess

VALUES = ["'2024-02-29'", "'2024-01-15 10:00:00+02:00'", "'1999-12-31 12:00'", "'0001-01-01 00:00:00'",
          "'9999-12-31'", "'2000-01-01T00:00:00'", "'12:30:45'", "'12:30'", "'2024-13-01'", "'2024-02-30'",
          "'hello'", "NULL", "2460000.5", "0", "-86400", "1700000000", "1700000000.5", "253402300799",
          "'2023-03-31 23:59:59.999'", "'2024-06-15 08:07:06.5Z'", "'-0010-05-05'", "2451545.0", "'2451545'",
          "' 2460000 '", "'2021-08-01 25:00'", "86400", "5373484.4", "'2020-02-29 12:00:00.123456'"]
MODS = ["'+1 day'", "'-1 days'", "'+36 hours'", "'-90 minutes'", "'+1.5 days'", "'+13 months'", "'-12 months'",
        "'+1 year'", "'-1 year'", "'start of month'", "'start of year'", "'start of day'", "'weekday 0'",
        "'weekday 1'", "'weekday 6'", "'weekday 7'", "'unixepoch'", "'auto'", "'julianday'", "'subsec'",
        "'floor'", "'ceiling'", "'+01:15:30'", "'-01:15:30'", "'+0001-02-03'", "'-0000-00-01'",
        "'+0001-01-01 12:00:00'", "'nonsense'", "'+7 days'", "'+30 seconds'", "'-0.5 seconds'",
        "'+1000000 days'", "'utc'"[0:0] + "'+2 months'", "' +1 day'", "'+1 DAYS'", "'Start of Month'"]
FMTS = ["'%Y-%m-%d %H:%M:%S'", "'%j %J'", "'%W %U %V %G %g'", "'%w %e %u'", "'%f %s'", "'%M %P %p %I %l %k'",
        "'%F %T %R'", "'%%'", "'%Q'", "'%d/%m'"]


def expr(r):
    v = r.choice(VALUES)
    mods = [r.choice(MODS) for _ in range(r.choice([0, 1, 1, 2, 3]))]
    fn = r.choice(["date", "time", "datetime", "julianday", "unixepoch", "strftime", "timediff"])
    if fn == "timediff":
        return f"timediff({v}, {r.choice(VALUES)})"
    args = ([r.choice(FMTS)] if fn == "strftime" else []) + [v] + mods
    return f"{fn}({', '.join(args)})"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--n", type=int, default=3000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    r = random.Random(a.seed)
    exprs = [expr(r) for _ in range(a.n)]
    con = sqlite3.connect(":memory:")
    sql = "".join(f"SELECT {e};\n" for e in exprs)
    out = subprocess.run([a.bin, "--json"], input=sql.encode(), capture_output=True).stdout.decode()
    differ = 0
    for e, line in zip(exprs, out.splitlines()):
        want = con.execute("SELECT " + e).fetchone()[0]
        got = json.loads(line)
        g = got["rows"][0][0] if got.get("ok") else ("ERROR " + got["error"]["message"])
        same = g == want or (isinstance(want, float) and isinstance(g, (int, float)) and abs(g - want) <= 1e-9 * max(1, abs(want)))
        if not same:
            differ += 1
            print(f"DIFF {e}: sqlite {want!r}, minidb {g!r}")
    print(f"{len(exprs)} expressions, {differ} differ")


if __name__ == "__main__":
    main()
