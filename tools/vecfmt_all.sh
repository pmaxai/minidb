#!/bin/sh
# Area vector_text, method digits: every one of the 2^32 floats written by
# vecfmt.c's integers is compared with printf (unittests/test_vecfmt.c, mode
# `all`), in an optimized build of the test against the fast build's objects.
# About 25 minutes of each core.   tools/vecfmt_all.sh [THREADS, default all cores]
cd "$(dirname "$0")/.." || exit 2
[ -f build/fast/vecfmt.o ] || ./build.sh > /dev/null || exit 2
threads=${1:-$(getconf _NPROCESSORS_ONLN)}
# shellcheck disable=SC2046
${CC:-gcc} -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror -Isrc -O2 -o build/test_vecfmt_all unittests/test_vecfmt.c \
    $(ls build/fast/*.o | grep -v '/main\.o$') -lm -lpthread || exit 2
exec build/test_vecfmt_all all "$threads"
