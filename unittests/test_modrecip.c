/* mod_by_recip (util.h) must equal C's % for every divisor > 0 and
 * dividend: random values of all sizes, multiples of c and their
 * neighbours (where the quotient estimate is off by one), and edges. */
#include "util.h"

#include <stdio.h>

static uint64_t rng = 88172645463325252ULL;
static uint64_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

int main(void) {
    const int64_t cs[] = {1, 2, 3, 7, 50, 999, 1000, 65536, 1000003, 2147483647, (1LL << 40) + 7,
                          (1LL << 51) + 3, (1LL << 52) - 1, 1LL << 52, INT64_MAX};
    long failures = 0, checked = 0;
    for (size_t ci = 0; ci < sizeof cs / sizeof cs[0]; ci++) {
        int64_t c = cs[ci];
        double rc = 1.0 / (double)c;
        for (long i = 0; i < 1000000; i++) {
            uint64_t r = next();
            int64_t v;
            switch (i % 6) {
            case 0: v = (int64_t)(r % 2000001) - 1000000; break;
            case 1: v = (int64_t)r; break;
            case 2: v = (int64_t)(r % (1ULL << 53)) - (1LL << 52); break;
            case 3: /* near a multiple of c (within ±2^52) */
            case 4: {
                int64_t q = c < (1LL << 40) ? (int64_t)(r % ((1ULL << 52) / (uint64_t)c + 1)) : (int64_t)(r % 3);
                __int128 w = (__int128)q * c + (int64_t)(r >> 60) % 3 - 1;
                if (w > INT64_MAX) w = INT64_MAX;
                v = (int64_t)w;
                if (i % 6 == 4) v = -v;
                break;
            }
            default: v = (int64_t)(r >> 1) * ((r & 1) ? 1 : -1); break;
            }
            checked++;
            if (mod_by_recip(v, c, rc) != v % c) {
                if (failures < 10) fprintf(stderr, "mod_by_recip(%lld, %lld) = %lld, %% gives %lld\n", (long long)v,
                                           (long long)c, (long long)mod_by_recip(v, c, rc), (long long)(v % c));
                failures++;
            }
        }
        const int64_t edges[] = {0, 1, -1, (1LL << 52) - 1, -(1LL << 52) + 1, 1LL << 52, -(1LL << 52), INT64_MAX,
                                 INT64_MIN + 1, c - 1, c, c < INT64_MAX ? c + 1 : c, -c};
        for (size_t e = 0; e < sizeof edges / sizeof edges[0]; e++) {
            checked++;
            if (mod_by_recip(edges[e], c, rc) != edges[e] % c) failures++;
        }
    }
    printf("mod_by_recip: %ld values, %ld wrong\n", checked, failures);
    return failures != 0;
}
