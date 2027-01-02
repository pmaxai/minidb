#!/bin/sh
# Checks the side of the engine that this machine does not run, without a
# cross compiler or an emulator:
#  1. every source compiles without a warning for ARM64 on x86-64, for
#     x86-64 on ARM64 (clang only compiles; the headers of this machine's
#     glibc stand in, with their few own places replaced);
#  2. a build with all x86 code taken out and the NEON kernels running on
#     the C model of the intrinsics (unittests/neon_model.h) passes the
#     tests: tools/arm64.sh [arguments for tests/run.py, default --quick].
set -e
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"; [ ! -f minidb.x86 ] || mv minidb.x86 minidb' EXIT

if command -v clang >/dev/null; then
    here=$(uname -m)
    if [ "$here" = aarch64 ]; then there=x86_64 arch="x86-64-v2 -DSYS_arch_prctl=158"; else there=aarch64 arch=armv8-a; fi
    sys=$tmp/sys inc=/usr/include/$here-linux-gnu
    mkdir -p "$sys/bits" "$sys/gnu"
    printf '#define __WORDSIZE 64\n#define __WORDSIZE_TIME64_COMPAT32 0\n#define __SYSCALL_WORDSIZE 64\n' > "$sys/bits/wordsize.h"
    : > "$sys/gnu/stubs.h"
    echo '#include <bits/libm-simd-decl-stubs.h>' > "$sys/bits/math-vector.h"
    sed '/__cleanup_fct_attribute/d' "$inc/bits/pthreadtypes-arch.h" > "$sys/bits/pthreadtypes-arch.h"
    for f in src/*.c; do
        clang --target=$there-linux-gnu -isystem "$sys" -isystem "$inc" -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
            -Isrc -O2 -march=$arch -c -o "$tmp/x.o" "$f"
    done
    echo "ok   all sources compile for $there"
else
    echo "skip compiling for the other processor: needs clang"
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
