#!/bin/bash
# The unit tests against the checking build that is there (build/check, by
# ./build.sh check), on all cores: as ./build.sh unit, which builds it first.
#   tools/unit_tests.sh [NAME…, default all]
# Prints what fails and the last line; exits 1 if one does.
cd "$(dirname "$0")/.." || exit 1
[ $# -gt 0 ] || set -- $(basename -s .c unittests/test_*.c)
out=$(printf '%s\n' "$@" | xargs -P "$(getconf _NPROCESSORS_ONLN)" -I{} sh -c '
    LIB=$(ls build/check/*.o | grep -v "/main\.o$")
    ${CC:-gcc} -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror -Isrc -O1 -g -fsanitize=address,undefined \
        -fno-sanitize-recover=all -fno-omit-frame-pointer -o build/{} unittests/{}.c $LIB -lm -lpthread > build/{}.log 2>&1 &&
        build/{} >> build/{}.log 2>&1 && echo "ok {}" || { tail -n 5 build/{}.log; echo "FAIL {}"; }')
echo "$out" | grep -v "^ok "
echo "$(echo "$out" | grep -c "^ok ") unit tests ok, $(echo "$out" | grep -c "^FAIL ") failed"
! echo "$out" | grep -q "^FAIL "
