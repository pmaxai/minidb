#!/bin/sh
# Checks the ARM64 side of the engine on an x86-64 Linux machine without a
# cross compiler or an emulator:
#  1. every source compiles without a warning for ARM64 (clang only
#     compiles; glibc's x86 headers stand in, with their few
#     x86-only places replaced);
#  2. a build with all x86 code taken out and the NEON kernels running on
#     the C model of the intrinsics (unittests/neon_model.h) passes the
#     tests: tools/arm64.sh [arguments for tests/run.py, default --quick].
set -e
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"; [ ! -f minidb.x86 ] || mv minidb.x86 minidb' EXIT

if command -v clang >/dev/null; then
    sys=$tmp/sys inc=/usr/include/x86_64-linux-gnu
    mkdir -p "$sys/bits" "$sys/gnu"
    printf '#define __WORDSIZE 64\n#define __WORDSIZE_TIME64_COMPAT32 0\n#define __SYSCALL_WORDSIZE 64\n' > "$sys/bits/wordsize.h"
    : > "$sys/gnu/stubs.h"
    sed '/__cleanup_fct_attribute/d' $inc/bits/pthreadtypes-arch.h > "$sys/bits/pthreadtypes-arch.h"
    for f in src/*.c; do
        clang --target=aarch64-linux-gnu -isystem "$sys" -isystem $inc -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
            -Isrc -O2 -march=armv8-a -c -o "$tmp/x.o" "$f"
    done
    echo "ok   all sources compile for ARM64"
else
    echo "skip compiling for ARM64: needs clang"
fi

cp -r src unittests "$tmp/"
sed -i 's/defined(__x86_64__)/0/g; s/defined(__i386__)/0/g; s/defined(__SSE2__)/0/g' "$tmp"/src/*.[ch]
mkdir "$tmp/o"
(cd "$tmp" && ls src/*.c | xargs -P "$(nproc)" -I{} sh -c \
    'gcc -std=c17 -D_GNU_SOURCE -DNEON_MODEL -Wall -Wextra -Werror -Isrc -O2 -march=native -c -o "o/$(basename "$1" .c).o" "$1"' _ {} &&
    gcc -o minidb o/*.o -lm -lpthread)
mv minidb minidb.x86
cp "$tmp/minidb" minidb
[ $# -gt 0 ] || set -- --quick
python3 tests/run.py "$@"
