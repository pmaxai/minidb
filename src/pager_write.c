/* The pager's writing side: see pager_int.h. */
#include "pager_int.h"

#include "filelock.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

/* ---- free pages ---- */

static int by_page_desc(const void *a, const void *b) {
    PageNo x = *(const PageNo *)a, y = *(const PageNo *)b;
    return (x < y) - (x > y);
}

static void sort_ready(Pager *p) { /* taken from the end: lowest page first */
    if (p->ready.len > 1) qsort(p->ready.items, p->ready.len, sizeof(PageNo), by_page_desc);
}

/* The oldest generation any process reads, or limit. */
static uint64_t oldest_reader(Pager *p, uint64_t limit) {
    uint64_t g = fl_oldest_reader(p->fd, limit);
    if (g > limit) g = limit;
    pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < p->pins.len; i++) {
        if (p->pins.items[i].gen < g) g = p->pins.items[i].gen;
    }
    pthread_mutex_unlock(&p->mu);
    return g;
}

bool pager_begin(Pager *p, const PagerView *v) {
    uint8_t copy[PAGE_SIZE];
    const uint8_t *m = p->meta; /* this process made it: nothing to check */
    if (!v->gen || p->meta_gen != v->gen || pager_newer(p, v->gen)) {
        if (!pager_newest_meta(p, copy) || pg_u64(copy + 16) != v->gen) return false;
        m = copy;
    }
    p->running = true;
    p->root_chain = pg_u32(m + 28);
    p->next_gen = v->gen + 1;
    p->base_count = p->next_count = v->page_count;
    /* a page freed by commit f is used by readers of generations before f */
    p->safe = oldest_reader(p, v->gen);
    p->waiting.len = p->ready.len = p->freed.len = 0;
    p->chunks = pg_u32(m + 36);
    p->chunk_blocked = false;
    p->flushed = false;
    p->npend = 0;
    size_t at = META_BODY + (pg_u32(m + 28) ? 0 : pg_u32(m + 32));
    for (int g = pg_u16(m + 40); g > 0; g--) {
        uint64_t gen = pg_u64(m + at);
        uint32_t n = pg_u32(m + at + 8);
        at += 12;
        for (uint32_t i = 0; i < n; i++, at += 4) {
            FreeEnt e = {pg_u32(m + at), gen};
            if (e.no < 2 || e.no >= p->base_count) return false;
            if (gen <= p->safe) vec_push(&p->ready, e.no);
            else vec_push(&p->waiting, e);
        }
    }
    sort_ready(p);
    return true;
}

uint64_t pager_next_gen(const Pager *p) { return p->next_gen; }

/* Takes up the first free chunk; false if there is none to use now. */
static bool take_chunk(Pager *p) {
    if (!p->chunks || p->chunk_blocked) return false;
    PageNo no = p->chunks;
    const uint8_t *c = no < p->base_count ? pager_page(p, no) : NULL;
    if (!c || pg_type(c) != PG_FREE || pg_count(c) > CHUNK_MAX || pg_u64(c + PAGE_HDR) > p->safe) {
        p->chunk_blocked = true;
        return false;
    }
    for (uint32_t i = 0; i < pg_count(c); i++) {
        PageNo n = pg_u32(c + PAGE_HDR + 8 + 4 * (size_t)i);
        if (n >= 2 && n < p->base_count) vec_push(&p->ready, n);
    }
    sort_ready(p);
    p->chunks = pg_aux(c);
    vec_push(&p->freed, no); /* (the last commit's image still has it) */
    return p->ready.len > 0;
}

PageNo pager_alloc(Pager *p) {
    while (!p->ready.len) {
        if (!take_chunk(p)) return p->next_count++;
    }
    return vec_pop(&p->ready);
}

/* ---- pages of the running commit ---- */

static uint32_t *pend_find(Pager *p, PageNo n) {
    uint32_t i = (n * 2654435761u) & (PEND_SLOTS - 1);
    while (p->pend_slot[i] && p->pend_no[p->pend_slot[i] - 1] != n) i = (i + 1) & (PEND_SLOTS - 1);
    return &p->pend_slot[i];
}

const uint8_t *pager_new_page(Pager *p, PageNo n) {
    if (p->npend) {
        uint32_t s = *pend_find(p, n);
        if (s) return p->pend + (size_t)(s - 1) * PAGE_SIZE;
    }
    return n >= 2 && n < p->next_count ? pager_mapped(p, n) : NULL;
}

void pager_free(Pager *p, PageNo n, uint64_t birth) {
    if (n < 2 || n >= p->next_count) return;
    if (birth == p->next_gen) vec_push(&p->ready, n); /* (its buffer is written over or left as garbage) */
    else vec_push(&p->freed, n);
}

typedef struct PendRef {
    PageNo no;
    uint32_t at;
} PendRef;

static int by_ref(const void *a, const void *b) {
    PageNo x = ((const PendRef *)a)->no, y = ((const PendRef *)b)->no;
    return (x > y) - (x < y);
}

/* Writes the waiting pages in page order, runs of consecutive pages with
 * one pwritev each. */
static bool flush_pending(Pager *p) {
    if (!p->npend) return true;
    PendRef *ord = xmalloc(sizeof(PendRef) * p->npend);
    for (size_t i = 0; i < p->npend; i++) ord[i] = (PendRef){p->pend_no[i], (uint32_t)i};
    qsort(ord, p->npend, sizeof *ord, by_ref);
    bool ok = true;
    struct iovec iov[64];
    for (size_t i = 0; i < p->npend && ok;) {
        PageNo first = ord[i].no;
        int k = 0;
        while (i < p->npend && k < 64 && ord[i].no == first + (PageNo)k) {
            iov[k].iov_base = p->pend + (size_t)ord[i].at * PAGE_SIZE;
            iov[k].iov_len = PAGE_SIZE;
            i++, k++;
        }
        ssize_t w;
        do w = pwritev(p->fd, iov, k, page_off(first));
        while (w < 0 && errno == EINTR);
        if (w != (ssize_t)k * PAGE_SIZE) { /* (a short write: the rest page by page) */
            for (int m = (int)(w > 0 ? w / PAGE_SIZE : 0); m < k && ok; m++) {
                ok = pager_full_pwrite(p->fd, iov[m].iov_base, PAGE_SIZE, page_off(first + (PageNo)m));
            }
        }
    }
    free(ord);
    memset(p->pend_slot, 0, sizeof(uint32_t) * PEND_SLOTS);
    p->npend = 0;
    return ok;
}

bool pager_write(Pager *p, PageNo n, const uint8_t *buf) {
    if (n < 2 || n >= p->next_count) return false;
    if (!p->pend) {
        p->pend = xmalloc((size_t)PEND_MAX * PAGE_SIZE);
        p->pend_no = xmalloc(sizeof(PageNo) * PEND_MAX);
        p->pend_slot = xcalloc(PEND_SLOTS, sizeof(uint32_t));
    }
    uint32_t *s = pend_find(p, n);
    if (!*s) {
        if (p->npend == PEND_MAX) {
            if (!flush_pending(p)) return false;
            p->flushed = true;
            s = pend_find(p, n);
        }
        p->pend_no[p->npend] = n;
        *s = (uint32_t)++p->npend;
    }
    memcpy(p->pend + (size_t)(*s - 1) * PAGE_SIZE, buf, PAGE_SIZE);
    return true;
}

/* ---- chains ---- */

PageNo pager_write_chain(Pager *p, const uint8_t *data, size_t len) {
    size_t n = (len + CHAIN_DATA - 1) / CHAIN_DATA;
    PageNo next = 0;
    uint8_t buf[PAGE_SIZE];
    if (!n) n = 1;
    /* back to front, so that each page knows its successor */
    PageNo *no = xmalloc(sizeof(PageNo) * n);
    for (size_t i = 0; i < n; i++) no[i] = pager_alloc(p);
    for (size_t i = n; i-- > 0;) {
        size_t off = i * CHAIN_DATA, m = len - off < CHAIN_DATA ? len - off : CHAIN_DATA;
        pg_init(buf, PG_CHAIN, 0, next, p->next_gen);
        if (m) memcpy(buf + PAGE_HDR, data + off, m);
        next = no[i];
        if (!pager_write(p, next, buf)) {
            next = 0;
            break;
        }
    }
    free(no);
    return next;
}

bool pager_read_chain(Pager *p, PageNo first, uint8_t *out, size_t len) {
    while (len) {
        const uint8_t *c = pager_page(p, first);
        if (!c || pg_type(c) != PG_CHAIN) return false;
        size_t n = len < CHAIN_DATA ? len : CHAIN_DATA;
        memcpy(out, c + PAGE_HDR, n);
        out += n, len -= n;
        first = pg_aux(c);
    }
    return true;
}

bool pager_free_chain(Pager *p, PageNo first) {
    for (uint32_t guard = 0; first && guard <= p->next_count; guard++) {
        const uint8_t *c = first < p->next_count ? pager_new_page(p, first) : NULL;
        if (!c || pg_type(c) != PG_CHAIN) return false;
        PageNo next = pg_aux(c);
        pager_free(p, first, pg_gen(c));
        first = next;
    }
    return first == 0;
}

/* ---- commit ---- */

/* Moves the n pages at from into a new chunk page on top of the chain. */
static bool spill_chunk(Pager *p, const PageNo *from, uint32_t n, uint64_t gen) {
    uint8_t buf[PAGE_SIZE];
    PageNo no = p->ready.len ? vec_pop(&p->ready) : p->next_count++;
    pg_init(buf, PG_FREE, n, p->chunks, p->next_gen);
    pg_put_u64(buf + PAGE_HDR, gen);
    for (uint32_t i = 0; i < n; i++) pg_put_u32(buf + PAGE_HDR + 8 + 4 * (size_t)i, from[i]);
    p->chunks = no;
    return pager_write(p, no, buf);
}

static int by_free_gen(const void *a, const void *b) {
    const FreeEnt *x = a, *y = b;
    if (x->gen != y->gen) return (x->gen < y->gen) - (x->gen > y->gen); /* newest first */
    return (x->no > y->no) - (x->no < y->no);
}

/* Bytes of the waiting pages' groups in the meta page (sorted by gen). */
static size_t waiting_bytes(const Pager *p) {
    size_t b = 0;
    for (size_t i = 0; i < p->waiting.len; i++) {
        b += 4 + (i == 0 || p->waiting.items[i].gen != p->waiting.items[i - 1].gen ? 12 : 0);
    }
    return b;
}

/* Brings the free pages down to what the meta page holds inline: this
 * commit's go to chunks first, then the older ones (usable sooner: on
 * top of the chain). */
static bool spill_free(Pager *p) {
    bool ok = true;
    size_t ready_max = 200;
    if (p->freed.len > 200) {
        while (p->freed.len && ok) {
            uint32_t n = p->freed.len < CHUNK_MAX ? (uint32_t)p->freed.len : CHUNK_MAX;
            p->freed.len -= n;
            ok = spill_chunk(p, p->freed.items + p->freed.len, n, p->next_gen);
        }
    }
    if (p->waiting.len > 1) qsort(p->waiting.items, p->waiting.len, sizeof(FreeEnt), by_free_gen);
    while (ok && p->waiting.len && waiting_bytes(p) + 12 + 4 * p->freed.len > FREE_BYTES_MAX) {
        /* the oldest ones (at the end); the chunk is as new as its newest */
        PageNo no[CHUNK_MAX];
        uint32_t n = p->waiting.len < CHUNK_MAX ? (uint32_t)p->waiting.len : CHUNK_MAX;
        p->waiting.len -= n;
        for (uint32_t i = 0; i < n; i++) no[i] = p->waiting.items[p->waiting.len + i].no;
        ok = spill_chunk(p, no, n, p->waiting.items[p->waiting.len].gen);
    }
    size_t used = waiting_bytes(p) + 24 + 4 * p->freed.len;
    if (used + 4 * ready_max > FREE_BYTES_MAX) ready_max = used < FREE_BYTES_MAX ? (FREE_BYTES_MAX - used) / 4 : 0;
    while (ok && p->ready.len > ready_max) {
        PageNo no[CHUNK_MAX];
        uint32_t n = p->ready.len - 1 < CHUNK_MAX ? (uint32_t)p->ready.len - 1 : CHUNK_MAX;
        if (!n) break; /* (one page left: it would hold only itself) */
        p->ready.len -= n;
        memcpy(no, p->ready.items + p->ready.len, sizeof(PageNo) * n);
        ok = spill_chunk(p, no, n, 1);
    }
    return ok;
}

static size_t put_group(uint8_t *m, size_t at, uint64_t gen, const PageNo *no, size_t n) {
    pg_put_u64(m + at, gen);
    pg_put_u32(m + at + 8, (uint32_t)n);
    at += 12;
    for (size_t i = 0; i < n; i++, at += 4) pg_put_u32(m + at, no[i]);
    return at;
}

/* The meta page of the running commit; *listed: it names every page the
 * commit wrote. */
static void build_meta(Pager *p, uint8_t *m, const void *root, uint32_t root_len, PageNo chain, bool *listed) {
    pager_meta_head(m, p->next_gen, p->next_count);
    pg_put_u32(m + 28, chain);
    pg_put_u32(m + 32, root_len);
    pg_put_u32(m + 36, p->chunks);
    size_t at = META_BODY;
    if (!chain && root_len) {
        memcpy(m + at, root, root_len);
        at += root_len;
    }
    int groups = 0;
    if (p->ready.len) at = put_group(m, at, 1, p->ready.items, p->ready.len), groups++;
    for (size_t i = 0; i < p->waiting.len;) {
        size_t j = i;
        PageNo no[FREE_BYTES_MAX / 4];
        while (j < p->waiting.len && p->waiting.items[j].gen == p->waiting.items[i].gen) {
            no[j - i] = p->waiting.items[j].no;
            j++;
        }
        at = put_group(m, at, p->waiting.items[i].gen, no, j - i), groups++;
        i = j;
    }
    if (p->freed.len) at = put_group(m, at, p->next_gen, p->freed.items, p->freed.len), groups++;
    pg_put_u16(m + 40, (uint16_t)groups);
    /* the pages written, when they fit: those freed again are left out
     * (the next commit may reuse them, and a crash then must not make
     * this commit look unfinished) */
    *listed = false;
    if (!p->flushed && p->npend * 8 <= META_SUM - at) {
        uint32_t n = 0;
        for (size_t i = 0; i < p->npend; i++) {
            const uint8_t *b = p->pend + i * PAGE_SIZE;
            bool freed = false;
            for (size_t k = 0; k < p->ready.len && !freed; k++) freed = p->ready.items[k] == p->pend_no[i];
            if (freed) continue;
            pg_put_u32(m + at, p->pend_no[i]);
            pg_put_u32(m + at + 4, pager_page_sum(b));
            at += 8, n++;
        }
        pg_put_u16(m + 42, (uint16_t)n);
        *listed = true;
    }
    pager_meta_finish(m);
}

bool pager_commit(Pager *p, PagerView *v, const void *root, uint32_t root_len) {
    if (!p->running) return false;
    PageNo chain = 0;
    if (root_len > ROOT_INLINE_MAX && !(chain = pager_write_chain(p, root, root_len))) return false;
    /* the previous root record's chain goes with it */
    if (p->root_chain && !pager_free_chain(p, p->root_chain)) return false;
    if (!spill_free(p)) return false;
    bool listed;
    p->meta_gen = 0;
    build_meta(p, p->meta, root, root_len, chain, &listed);
    /* one sync when the meta lists every page written (checked at open)
     * and the commit before it is on disk: this process synced it; what
     * another process wrote may still wait for a sync it died before.
     * Else the data first, then the meta. */
    if (!flush_pending(p)) return false;
    if ((!listed || p->synced != v->gen) && file_sync(p->fd) != 0) return false;
    off_t at = page_off((PageNo)slot_of(p->next_gen));
    if (!pager_full_pwrite(p->fd, p->meta, PAGE_SIZE, at) || file_sync(p->fd) != 0) {
        /* others may have seen it, but it is not safe on disk: withdraw it */
        uint8_t zero[PAGE_SIZE] = {0};
        if (pager_full_pwrite(p->fd, zero, PAGE_SIZE, at)) file_sync(p->fd);
        return false;
    }
    p->synced = p->meta_gen = p->next_gen;
    p->running = false;
    pager_raise_limit(p, p->next_count);
    uint8_t *copy = root_len ? xmalloc(root_len) : NULL;
    if (root_len) memcpy(copy, root, root_len);
    free(v->root);
    *v = (PagerView){p->next_gen, p->next_count, copy, root_len};
    return true;
}

void pager_rollback(Pager *p) {
    if (p->npend) memset(p->pend_slot, 0, sizeof(uint32_t) * PEND_SLOTS);
    p->npend = 0;
    p->running = false;
}

bool pager_each_page(Pager *p, const PagerView *v, void (*fn)(void *ud, PageNo n, bool used), void *ud) {
    uint8_t m[PAGE_SIZE];
    if (!pager_newest_meta(p, m) || !pager_begin(p, v)) {
        pager_rollback(p);
        return false;
    }
    for (size_t i = 0; i < p->ready.len; i++) fn(ud, p->ready.items[i], false);
    for (size_t i = 0; i < p->waiting.len; i++) fn(ud, p->waiting.items[i].no, false);
    PageNo c = p->chunks;
    pager_rollback(p);
    uint32_t guard = 0;
    for (; c && guard < v->page_count; guard++) {
        const uint8_t *b = pager_page(p, c);
        if (!b || pg_type(b) != PG_FREE || pg_count(b) > CHUNK_MAX) return false;
        fn(ud, c, true);
        for (uint32_t i = 0; i < pg_count(b); i++) fn(ud, pg_u32(b + PAGE_HDR + 8 + 4 * (size_t)i), false);
        c = pg_aux(b);
    }
    PageNo r = pg_u32(m + 28);
    for (size_t left = r ? v->root_len : 0; left;) {
        const uint8_t *b = pager_page(p, r);
        if (!b || pg_type(b) != PG_CHAIN) return false;
        fn(ud, r, true);
        r = pg_aux(b);
        left -= left < CHAIN_DATA ? left : CHAIN_DATA;
    }
    return c == 0;
}
