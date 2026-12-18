#!/bin/sh
# Build minidb.
#   ./build.sh         fast build    -> ./minidb
#   ./build.sh check   checking build (sanitizers) -> ./minidb-check
#   ./build.sh unit    build and run the unit tests in unittests/
set -e
cd "$(dirname "$0")"

if [ -n "$CC" ]; then :; elif command -v gcc >/dev/null 2>&1; then CC=gcc; else CC=clang; fi

SRCS=$(ls src/*.c)
LIB_SRCS=$(ls src/*.c | grep -v '^src/main\.c$')
COMMON="-std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror -Isrc"
LIBS="-lm -lpthread"

case "$1" in
check)
    # shellcheck disable=SC2086
    $CC $COMMON -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
        -fno-omit-frame-pointer -o minidb-check $SRCS $LIBS
    ;;
unit)
    mkdir -p build
    status=0
    for t in unittests/test_*.c; do
        name=$(basename "$t" .c)
        # shellcheck disable=SC2086
        $CC $COMMON -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
            -fno-omit-frame-pointer -o "build/$name" "$t" $LIB_SRCS $LIBS
        if "./build/$name"; then echo "ok   $name"; else echo "FAIL $name"; status=1; fi
    done
    exit $status
    ;;
""|fast)
    # shellcheck disable=SC2086
    $CC $COMMON -O2 -march=native -o minidb $SRCS $LIBS
    ;;
*)
    echo "usage: ./build.sh [check|unit]" >&2
    exit 2
    ;;
esac
