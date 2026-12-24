/* Compact int8 copies of vector columns with exact error bounds: see
 * vcache.h. */
#include "vcache_int.h"
#include "cacheset.h"
#include "threads.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bigmem.h"
#include "neon.h"
#include "util.h"
#include "vcache_kern.h"


/* ---- int8 × int16 dot products ---- */

static int64_t dot_scalar(const int16_t *q, const int8_t *c, uint32_t n) {
    int64_t s = 0;
    for (uint32_t i = 0; i < n; i++) s += (int32_t)q[i] * c[i];
    return s;
}

#ifdef HAVE_X86
__attribute__((target("avx2"))) static int64_t dot_avx2(const int16_t *q, const int8_t *c, uint32_t n) {
    __m256i acc0 = _mm256_setzero_si256(), acc1 = acc0;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i c0 = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(c + i)));
        __m256i c1 = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(c + i + 16)));
        acc0 = _mm256_add_epi32(acc0, _mm256_madd_epi16(c0, _mm256_loadu_si256((const __m256i *)(q + i))));
        acc1 = _mm256_add_epi32(acc1, _mm256_madd_epi16(c1, _mm256_loadu_si256((const __m256i *)(q + i + 16))));
    }
    for (; i + 16 <= n; i += 16) {
        __m256i c0 = _mm256_cvtepi8_epi16(_mm_loadu_si128((const __m128i *)(c + i)));
        acc0 = _mm256_add_epi32(acc0, _mm256_madd_epi16(c0, _mm256_loadu_si256((const __m256i *)(q + i))));
    }
    /* each lane holds at most 2 × 24 products of |q| ≤ 32767, |c| ≤ 127
     * per 384 dims: well inside int32; summed in 64 bits */
    __m256i acc = _mm256_add_epi32(acc0, acc1);
    int32_t lanes[8];
    _mm256_storeu_si256((__m256i *)lanes, acc);
    int64_t s = 0;
    for (int j = 0; j < 8; j++) s += lanes[j];
    for (; i < n; i++) s += (int32_t)q[i] * c[i];
    return s;
}
#endif

#ifdef HAVE_X86
__attribute__((target("avx512f,avx512bw"))) static int64_t dot_avx512(const int16_t *q, const int8_t *c, uint32_t n) {
    __m512i acc0 = _mm512_setzero_si512(), acc1 = acc0;
    uint32_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i c0 = _mm512_cvtepi8_epi16(_mm256_loadu_si256((const __m256i *)(c + i)));
        __m512i c1 = _mm512_cvtepi8_epi16(_mm256_loadu_si256((const __m256i *)(c + i + 32)));
        acc0 = _mm512_add_epi32(acc0, _mm512_madd_epi16(c0, _mm512_loadu_si512((const void *)(q + i))));
        acc1 = _mm512_add_epi32(acc1, _mm512_madd_epi16(c1, _mm512_loadu_si512((const void *)(q + i + 32))));
    }
    for (; i + 32 <= n; i += 32) {
        __m512i c0 = _mm512_cvtepi8_epi16(_mm256_loadu_si256((const __m256i *)(c + i)));
        acc0 = _mm512_add_epi32(acc0, _mm512_madd_epi16(c0, _mm512_loadu_si512((const void *)(q + i))));
    }
    int64_t s = _mm512_reduce_add_epi32(_mm512_add_epi32(acc0, acc1));
    for (; i < n; i++) s += (int32_t)q[i] * c[i];
    return s;
}
#endif

int64_t (*vc_dot)(const int16_t *, const int8_t *, uint32_t) = NULL;
bool vc_use_vnni;

/* ---- coding rows ---- */

static void (*stat_k)(const float *, uint32_t, double *, float *) = NULL;
static double (*code_k)(const float *, uint32_t, float, double, double, int8_t *, int) = NULL;

/* Codes row r's vector at position i; false if it has none usable. */
void vc_pick(void) {
    if (vc_dot) return;
    vc_dot = dot_scalar;
    stat_k = vc_stat_scalar;
    code_k = vc_code_scalar;
#ifdef HAVE_X86
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
        vc_dot = dot_avx2;
        stat_k = vc_stat_avx2;
        code_k = vc_code_avx2;
    }
    if (__builtin_cpu_supports("avx512bw") && !getenv("MINIDB_SQ8_AVX2")) {
        vc_dot = dot_avx512;
        vc_use_vnni = __builtin_cpu_supports("avx512vnni") && !getenv("MINIDB_SQ8_NO_VNNI");
    }
#endif
#ifdef HAVE_NEON
    vc_dot = neon_dot_i16_i8;
    stat_k = neon_stat;
    code_k = neon_code;
#endif
}

/* The 4-bit copy of row i (x·rn): codes −7…7 for the best of three
 * scales (clipping the largest values can lower the error; the error is
 * measured on the codes kept, so the bounds stay rigorous), stored as
 * nibbles code + 8: in each chunk of 128 dims, byte j holds dim j (low
 * nibble) and dim j + 64 (high); dims past the end hold 8 (their query
 * part is 0). */
static void code4_row(VCache *vc, size_t i, const float *x, double rn, double mxn) {
    uint32_t d = vc->dims; /* ≤ 4096 (vcache_get) */
    int8_t tmp[4096], best[4096];
    double be = INFINITY;
    float binv = 1.0f;
    static const double clip[3] = {1.0, 0.8, 0.62};
    for (int t = 0; t < 3; t++) {
        float s = mxn > 0 ? (float)(7.0 / (mxn * clip[t])) : 1.0f, inv = 1.0f / s;
        double e2 = code_k(x, d, (float)(rn * s), rn, inv, tmp, 7);
        if (e2 < be) {
            be = e2;
            binv = inv;
            memcpy(best, tmp, d);
        }
    }
    uint8_t *o = vc->codes4 + i * (vc->pad4 / 2);
    for (uint32_t b = 0; b < vc->pad4; b += 128) {
        for (uint32_t j = 0; j < 64; j++) {
            uint32_t a = b + j, c = b + 64 + j;
            int lo = a < d ? best[a] + 8 : 8, hi = c < d ? best[c] + 8 : 8;
            o[b / 2 + j] = (uint8_t)(lo | hi << 4);
        }
    }
    vc->inv4[i] = binv;
    vc->err4[i] = (float)(sqrt(be) * (1 + 1e-5) + 1e-6);
}

/* Slot i gets row r (the caller holds a reference for it). */
static bool code_row(VCache *vc, size_t i, Row *r) {
    Value v = r->vals[vc->col];
    vc->slots.row[i] = r;
    vc->inv[i] = 0; /* (0 marks a row without codes, … */
    vc->err[i] = v.type == VT_NULL ? 0 : -1; /* … this one of a vector that has distances, or is no vector) */
    if (v.type != VT_VECTOR || v.n != vc->dims) return false;
    uint32_t d = vc->dims;
    double ss;
    float mx;
    stat_k(v.u.v, d, &ss, &mx);
    if (!isfinite(ss) || !isfinite(mx)) return false;
    if (!vc->l2 && !(ss > 1e-30)) { /* (less: floats lose squares) */
        if (mx == 0) vc->err[i] = 0;
        return false;
    }
    double rn = vc->l2 ? 1.0 : 1.0 / sqrt(ss); /* x·rn is the unit vector */
    double mxn = mx * rn;
    float s = mxn > 0 ? (float)(127.0 / mxn) : 1.0f, inv = 1.0f / s;
    double e2 = code_k(v.u.v, d, (float)(rn * s), rn, inv, vc->codes + i * d, 127);
    vc->inv[i] = inv;
    vc->err[i] = (float)(sqrt(e2) * (1 + 1e-5) + 1e-6);
    if (vc->norm2) vc->norm2[i] = ss;
    if (vc->csum) {
        const int8_t *c = vc->codes + i * d;
        int32_t cs = 0;
        for (uint32_t j = 0; j < d; j++) cs += c[j];
        vc->csum[i] = cs;
    }
    if (vc->pad4) code4_row(vc, i, v.u.v, rn, mxn);
    return true;
}

/* The table's rows lo … hi − 1 as slots lo + by …; again: slots whose row
 * is the same already are left as they are. */
typedef struct CodeJob {
    VCache *vc;
    const Table *t;
    size_t lo, hi, by;
    bool again;
    VEC(Row *) old; /* rows replaced: those of one memory chunk are let go by one thread */
} CodeJob;

static void *code_run(void *arg) {
    CodeJob *j = arg;
    Row *const *items = j->t->rows.items, **had = j->vc->slots.row + j->by;
    int col = j->vc->col;
    const bool again = j->again;
    /* as the f32 scan: row headers 32 rows ahead, vectors 8 ahead */
    enum { PF_ROW = 32, PF_VEC = 8 };
    for (size_t i = j->lo; i < j->hi; i++) {
        if (i + PF_ROW < j->hi && !(again && had[i + PF_ROW] == items[i + PF_ROW])) __builtin_prefetch(items[i + PF_ROW]);
        if (i + PF_VEC < j->hi && !(again && had[i + PF_VEC] == items[i + PF_VEC])) {
            Value pv = items[i + PF_VEC]->vals[col];
            if (pv.type == VT_VECTOR) {
                const char *pp = (const char *)pv.u.v;
                for (size_t off = 0; off < (size_t)pv.n * sizeof(float); off += 64) __builtin_prefetch(pp + off);
            }
        }
        Row *r = items[i];
        if (again && had[i] == r) continue; /* coded already */
        if (again && had[i]) vec_push(&j->old, had[i]);
        row_ref(r); /* (worker threads touch disjoint rows) */
        code_row(j->vc, i + j->by, r);
    }
    return NULL;
}

int vc_ncpu(void) { return threads_max(); }

static void resize(VCache *vc, size_t n) {
    slots_reserve(&vc->slots, n);
    if (n <= vc->cap) return;
    size_t cap = n + n / 4 + 16;
    vc->codes = mem_realloc(vc->codes, cap * vc->dims);
    vc->inv = mem_realloc(vc->inv, sizeof(float) * cap);
    vc->err = mem_realloc(vc->err, sizeof(float) * cap);
    if (vc->l2) vc->norm2 = mem_realloc(vc->norm2, sizeof(double) * cap);
    if (vc_use_vnni && vc->dims <= 512) vc->csum = mem_realloc(vc->csum, sizeof(int32_t) * cap);
    if (vc->pad4) {
        vc->codes4 = mem_realloc(vc->codes4, cap * (vc->pad4 / 2));
        vc->inv4 = mem_realloc(vc->inv4, sizeof(float) * cap);
        vc->err4 = mem_realloc(vc->err4, sizeof(float) * cap);
    }
    vc->cap = cap;
}

/* The numbers of slots from … from + n − 1 move down to to. */
static void move_slots(VCache *vc, size_t to, size_t from, size_t n) {
#define MOVE(a, w) \
    if (vc->a) memmove(vc->a + to * (size_t)(w), vc->a + from * (size_t)(w), sizeof *vc->a * n * (size_t)(w))
    MOVE(codes, vc->dims);
    MOVE(inv, 1);
    MOVE(err, 1);
    MOVE(norm2, 1);
    MOVE(csum, 1);
    MOVE(codes4, vc->pad4 / 2);
    MOVE(inv4, 1);
    MOVE(err4, 1);
#undef MOVE
}

/* Closes the gaps of the dead slots: a slot is its row's position again. */
static void pack(VCache *vc) {
    const RowSlots *s = &vc->slots;
    if (!s->dead.len) return;
    size_t to = s->dead.items[0];
    for (size_t i = 0; i < s->dead.len; i++) {
        const size_t from = (size_t)s->dead.items[i] + 1, end = i + 1 < s->dead.len ? s->dead.items[i + 1] : s->n;
        move_slots(vc, to, from, end - from);
        to += end - from;
    }
    free(slots_pack(&vc->slots));
}

/* Rows lo … hi − 1 of the table coded by all threads. */
static void code_rows(VCache *vc, const Table *t, size_t lo, size_t hi, size_t by, bool again) {
    const size_t todo = hi - lo;
    int nt = vc_ncpu();
    if ((size_t)nt > todo / 8192) nt = (int)(todo / 8192);
    if (nt < 1) nt = 1;
    CodeJob *jobs = xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (CodeJob){.vc = vc, .t = t, .lo = lo + todo * (size_t)k / (size_t)nt, .hi = lo + todo * (size_t)(k + 1) / (size_t)nt,
                            .by = by, .again = again};
    }
    threads_run(jobs, sizeof *jobs, nt, code_run);
    for (int k = 0; k < nt; k++) {
        for (size_t i = 0; i < jobs[k].old.len; i++) row_unref(jobs[k].old.items[i]);
        vec_free(&jobs[k].old);
    }
    free(jobs);
}

/* Slots lo … hi − 1 (all live) join the counts of rows without a distance,
 * or without codes. */
static void count(VCache *vc, size_t lo, size_t hi) {
    for (size_t i = lo; i < hi; i++) {
        vc->none += vc->inv[i] == 0;
        vc->nodd += vc->err[i] < 0;
    }
}

static void uncount(VCache *vc, size_t i) {
    vc->none -= vc->inv[i] == 0;
    vc->nodd -= vc->err[i] < 0;
}

/* The rows that differ, one by one; false if they are many, or not known. */
static bool update(VCache *vc, const Table *t) {
    RowSlots *s = &vc->slots;
    const size_t n = t->rows.len;
    RowDiff d = {.from = s->live};
    if (!s->live) return false;
    /* only rows appended since (an INSERT): the others are not looked at */
    const bool ok = (s->live <= n && table_grown_since(t, vc->version)) || slots_diff(s, t, vc->version, s->live / 8 + 16, &d);
    if (ok) {
        for (size_t i = 0; i < d.gone.len; i++) {
            uncount(vc, d.gone.items[i]);
            slots_drop(s, d.gone.items[i]);
        }
        slots_bury(s, d.gone.items, d.gone.len);
        for (size_t i = 0; i < d.changed.len; i++) {
            const size_t x = d.changed.items[i];
            Row *r = t->rows.items[d.pos.items[i]];
            uncount(vc, x);
            slots_drop(s, x);
            row_ref(r);
            code_row(vc, x, r);
            count(vc, x, x + 1);
        }
        /* (each gap makes finding a row's slot a little longer; closing them
         * moves up to all codes) */
        if (s->dead.len > s->live / 1024 + 64) pack(vc);
        const size_t more = n - d.from, at = s->n;
        resize(vc, at + more);
        if (more) code_rows(vc, t, d.from, n, at - d.from, false);
        s->n += more;
        s->live += more;
        count(vc, at, s->n);
    }
    rowdiff_free(&d);
    return ok;
}

/* Rows that are new or changed are coded; those without codes are counted. */
static void vc_sync(VCache *vc, const Table *t) {
    if (!update(vc, t)) { /* row by row: what is at its place already stays */
        RowSlots *s = &vc->slots;
        const size_t n = t->rows.len;
        pack(vc);
        resize(vc, n);
        for (size_t i = n; i < s->n; i++) slots_drop(s, i);
        for (size_t i = s->n; i < n; i++) s->row[i] = NULL;
        code_rows(vc, t, 0, n, 0, true);
        s->n = s->live = n;
        vc->none = vc->nodd = 0;
        count(vc, 0, n);
    }
    vc->version = t->version;
}

VCache *vcache_peek(Table *t, int col, bool l2) {
    if (col < 0 || col >= t->ncols || t->cols[col].vec_dims <= 0) return NULL;
    uint32_t dims = (uint32_t)t->cols[col].vec_dims;
    CacheSet *cs = cache_peek(t);
    if (!cs) return NULL;
    cache_build_lock(cs);
    const VCache *vc = cs->vcache;
    while (vc && !(vc->col == col && vc->l2 == l2 && vc->dims == dims)) vc = vc->next;
    cache_build_unlock(cs);
    return vc ? vcache_get(t, col, l2) : NULL;
}

VCache *vcache_get(Table *t, int col, bool l2) {
    if (col < 0 || col >= t->ncols || t->cols[col].vec_dims <= 0 || t->rows.len > UINT32_MAX) return NULL;
    CacheSet *cs = cache_use(t);
    if (!cs) return NULL;
    uint32_t dims = (uint32_t)t->cols[col].vec_dims;
    cache_build_lock(cs);
    vc_pick();
    VCache *vc = cs->vcache;
    while (vc && !(vc->col == col && vc->l2 == l2 && vc->dims == dims)) vc = vc->next;
    if (!vc) {
        vc = xcalloc(1, sizeof *vc);
        vc->col = col;
        vc->l2 = l2;
        vc->dims = dims;
        /* the 4-bit copy: a first pass that reads half the bytes (VNNI
         * kernel; lanes stay exact up to 4096 dims) */
        if (vc_use_vnni && dims <= 4096 && !getenv("MINIDB_SQ8_NO_4BIT")) vc->pad4 = (dims + 127) / 128 * 128;
        vc->version = UINT64_MAX;
        vc->next = cs->vcache;
        cs->vcache = vc;
    }
    if (vc->version != t->version || vc->slots.live != t->rows.len) vc_sync(vc, t);
    cache_build_unlock(cs);
    return vc->nodd ? NULL : vc;
}

size_t vcache_none(const VCache *vc) { return vc->none; }

void vcache_free_all(VCache *first) {
    for (VCache *vc = first, *next; vc; vc = next) {
        next = vc->next;
        mem_free(vc->codes);
        mem_free(vc->inv);
        mem_free(vc->err);
        mem_free(vc->norm2);
        mem_free(vc->csum);
        mem_free(vc->codes4);
        mem_free(vc->inv4);
        mem_free(vc->err4);
        slots_free(&vc->slots);
        free(vc);
    }
}

