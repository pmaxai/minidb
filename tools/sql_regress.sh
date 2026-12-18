#!/bin/sh
# SQL regression tests: every unittests/sql/NAME.sql is piped into
# `BIN --json` (default ./minidb-check, else ./minidb) and its output must
# equal unittests/sql/NAME.expected (checked against SQLite when written).
cd "$(dirname "$0")/.." || exit 2
BIN=${1:-./minidb-check}
[ -x "$BIN" ] || BIN=./minidb
status=0
for f in unittests/sql/*.sql; do
    exp="${f%.sql}.expected"
    if "$BIN" --json < "$f" 2>/tmp/sql_regress.err | cmp -s - "$exp" && ! grep -q "ERROR\|runtime error" /tmp/sql_regress.err; then
        echo "ok   $f"
    else
        echo "FAIL $f"
        status=1
    fi
done
exit $status
