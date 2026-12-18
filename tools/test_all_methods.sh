#!/bin/sh
# Runs the quick tests once per switchable method (SPEC "Alternatives"),
# in the fast build, or in the checking build with --check.
#   tools/test_all_methods.sh [--check]
# The method list comes from minidb_methods, so new methods are covered
# without editing this script.
cd "$(dirname "$0")/.." || exit 2
BIN=./minidb
[ "$1" = "--check" ] && BIN=./minidb-check
status=0
echo "SELECT area || ' ' || name FROM minidb_methods;" | "$BIN" --json |
    python3 -c 'import json,sys; [print(r[0]) for r in json.loads(sys.stdin.readline())["rows"]]' > /tmp/minidb_methods.txt
while read -r area name; do
    var=MINIDB_$(echo "$area" | tr 'a-z' 'A-Z')
    if env "$var=$name" python3 tests/run.py --quick $1 > /tmp/minidb_methods_run.log 2>&1; then
        echo "ok   $var=$name   $(grep total /tmp/minidb_methods_run.log)"
    else
        echo "FAIL $var=$name   $(grep total /tmp/minidb_methods_run.log)"
        status=1
    fi
done < /tmp/minidb_methods.txt
exit $status
