#!/bin/sh
# Looks for warnings another gcc could give (the organizer builds with gcc
# 12, where a warning ends the build; only 13 is here): which "may be used
# uninitialized" a compiler reports depends on what it inlines and which
# jumps it follows, so every source is compiled with settings that change
# just that. Prints the warnings, exits 1 if there are any. About 3 minutes.
#   tools/warnings.sh [FILE.c …, default src/*.c]
cd "$(dirname "$0")/.." || exit 1
[ $# -gt 0 ] || set -- src/*.c
bad=0
while read -r flags; do
    out=$(printf '%s\n' "$@" | xargs -P "$(getconf _NPROCESSORS_ONLN)" -I{} \
        sh -c "${CC:-gcc} -std=c17 -D_GNU_SOURCE -Wall -Wextra -Isrc $flags -c -o /dev/null \"\$1\"" _ {} 2>&1 | grep -A 3 "warning:")
    if [ -n "$out" ]; then
        bad=1
        printf '%s\n%s\n' "with $flags" "$out" | cut -c1-220
    fi
done <<'F'
-Os -march=x86-64-v2
-O1 -march=native -finline-functions -finline-small-functions -finline-limit=3000
-O2 -march=skylake-avx512 -fno-tree-vrp -fno-thread-jumps
-O2 -march=x86-64-v2 -fno-tree-vrp -fno-thread-jumps -finline-functions -finline-limit=3000
-O2 -march=x86-64-v4 -fno-tree-dominator-opts -fno-thread-jumps -finline-functions -finline-limit=3000
-O3 -march=x86-64-v2 -fno-tree-vrp -fno-thread-jumps
F
[ $bad = 0 ] && echo "ok   no warnings"
exit $bad
