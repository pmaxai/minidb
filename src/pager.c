#include "pager.h"

#include "filelock.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static const char MAGIC[8] = {'m', 'i', 'n', 'i', 'd', 'b', 0, 1};
#define FORMAT_VERSION 2
/* Meta page (little-endian):
 *   0 magic, 8 u32 version, 12 u32 page size, 16 u64 generation,
 *   24 u32 page count, 28 u32 root chain (0 = the root record is inline),
 *   32 u32 root length, 36 u32 free chunk chain, 40 u16 free groups,
 *   42 u16 pages written, then the inline root record, the free groups
 *   (u64 generation that freed them, u32 n, n × u32 page) and the pages
 *   this commit wrote (u32 page, u32 checksum); the last 8 bytes are the
 *   checksum of the rest.
 * A commit that lists its pages needs one sync: data and meta reach the
 * disk in any order, and at open a meta whose pages do not match is a
 * commit that never finished. No list (0 pages): nothing to check. */
#define META_BODY 44
#define META_SUM (PAGE_SIZE - 8)
#define ROOT_INLINE_MAX 1200
#define FREE_BYTES_MAX 1800
/* Free pages past the inline ones: chunk pages (PG_FREE: count, aux = the
 * next chunk, then u64 generation, count × u32), newest on top. Small
 * enough that what is left of a chunk taken up fits inline again. */
#define CHUNK_MAX 250

#define SEG_BITS 30 /* the file is mapped in pieces of 1 GB */
#define SEG_PAGES ((uint32_t)1 << (SEG_BITS - 12))
#define SEGS (1u << (32 - (SEG_BITS - 12)))

enum { PEND_MAX = 1024, PEND_SLOTS = 4096 };

typedef struct FreeEnt {
    PageNo no;
    uint64_t gen; /* the commit that freed it */
} FreeEnt;

typedef struct Pin {
    uint64_t gen;
    int n;
    bool told; /* other processes see it (a reader lock) */
} Pin;

struct Pager {
    int fd;
    uint8_t *seg[SEGS]; /* mapped pieces (NULL = not yet) */
    pthread_mutex_t mu; /* seg, pins */
    VEC(Pin) pins;      /* generations this process reads */
    bool writer;        /* holds the write lock: nobody else needs to know them */
    bool aside;         /* … taken with pager_lock_aside */
    uint64_t synced;    /* newest generation known to be on disk: made by this process */
    uint32_t limit;     /* pages of the newest generation seen: the file is at least this long */
    /* the running commit */
    bool running;
    uint64_t next_gen;
    uint32_t base_count, next_count;
    uint64_t safe;          /* pages freed by commits up to this one are reusable */
    VEC(FreeEnt) waiting;   /* free, but a reader may still need them */
    VEC(PageNo) ready;      /* reusable now, in descending order at the start */
    PageNo chunks;          /* free chunk chain */
    bool chunk_blocked;     /* its first chunk is still needed by a reader */
    VEC(PageNo) freed;      /* freed by the running commit */
    /* its written pages, kept until the commit (or until PEND_MAX are
     * waiting) and then written in page order, each run of consecutive
     * pages with one pwritev */
    uint8_t *pend;
    PageNo *pend_no;        /* page in each buffer; 0 = freed again */
    size_t npend;
    uint32_t *pend_slot;    /* open addressing: buffer + 1 by page */
    bool flushed;           /* pages went to the file before the commit: not listed */
    PageNo root_chain;      /* of the generation it builds on */
    uint64_t meta_gen;      /* generation in meta: the last commit's, while it is the newest */
    uint8_t meta[PAGE_SIZE];
};

void pg_init(uint8_t *p, int type, uint32_t count, uint32_t aux, uint64_t gen) {
    memset(p, 0, PAGE_SIZE);
    p[0] = (uint8_t)type;
    pg_put_u16(p + 2, (uint16_t)count);
    pg_put_u32(p + 4, aux);
    pg_put_u64(p + 8, gen);
}

/* Four multiply-rotate lanes over 8-byte words (a torn or missing page
 * write changes it); n is a multiple of 8. */
static uint64_t block_sum(const uint8_t *b, size_t n) {
    const uint64_t K = 0x9E3779B97F4A7C15ULL;
    uint64_t h[4] = {1, 2, 3, 4};
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        for (int j = 0; j < 4; j++) {
            uint64_t w;
            memcpy(&w, b + i + 8 * (size_t)j, 8);
            h[j] = (h[j] ^ w) * K;
            h[j] ^= h[j] >> 31;
        }
    }
    uint64_t r = n;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        r = (r ^ w) * K;
        r ^= r >> 31;
    }
    for (int j = 0; j < 4; j++) r = (r ^ h[j]) * K + (uint64_t)j;
    return r ^ (r >> 29);
}

static uint32_t page_sum(const uint8_t *b) { return (uint32_t)block_sum(b, PAGE_SIZE); }

static bool full_pread(int fd, uint8_t *buf, size_t n, off_t off) {
    while (n) {
        ssize_t r = pread(fd, buf, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        buf += r, n -= (size_t)r, off += r;
    }
    return true;
}

static bool full_pwrite(int fd, const uint8_t *buf, size_t n, off_t off) {
    while (n) {
        ssize_t r = pwrite(fd, buf, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        buf += r, n -= (size_t)r, off += r;
    }
    return true;
}

static off_t page_off(PageNo n) { return (off_t)n * PAGE_SIZE; }

/* ---- the mapping ---- */

static uint8_t *segment(Pager *p, uint32_t s) {
    uint8_t *m = __atomic_load_n(&p->seg[s], __ATOMIC_ACQUIRE);
    if (m) return m;
    pthread_mutex_lock(&p->mu);
    m = p->seg[s];
    if (!m) {
        /* (past the end of the file too: it grows into the mapping) */
        void *a = mmap(NULL, (size_t)1 << SEG_BITS, PROT_READ, MAP_SHARED, p->fd, (off_t)s << SEG_BITS);
        if (a != MAP_FAILED) {
            m = a;
            __atomic_store_n(&p->seg[s], m, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&p->mu);
    return m;
}

static const uint8_t *mapped(Pager *p, PageNo n) {
    uint8_t *m = segment(p, n / SEG_PAGES);
    return m ? m + (size_t)(n % SEG_PAGES) * PAGE_SIZE : NULL;
}

/* (Numbers past the file's end come from damaged pages: reading there
 * would fault.) */
const uint8_t *pager_page(Pager *p, PageNo n) {
    return n >= 2 && n < __atomic_load_n(&p->limit, __ATOMIC_RELAXED) ? mapped(p, n) : NULL;
}

static void raise_limit(Pager *p, uint32_t count) {
    uint32_t old = __atomic_load_n(&p->limit, __ATOMIC_RELAXED);
    while (count > old && !__atomic_compare_exchange_n(&p->limit, &old, count, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

/* ---- meta pages ---- */

static int slot_of(uint64_t gen) { return (int)(gen & 1); }

/* Checks a meta page copied to m. */
static bool meta_ok(const uint8_t *m) {
    if (memcmp(m, MAGIC, 8) != 0 || pg_u32(m + 8) != FORMAT_VERSION || pg_u32(m + 12) != PAGE_SIZE) return false;
    if (pg_u64(m + META_SUM) != block_sum(m, META_SUM)) return false;
    size_t root = pg_u32(m + 28) ? 0 : pg_u32(m + 32), at = META_BODY + root;
    if (pg_u32(m + 24) < 2 || at > META_SUM) return false;
    for (int g = pg_u16(m + 40); g > 0; g--) {
        if (at + 12 > META_SUM) return false;
        at += 12 + 4 * (size_t)pg_u32(m + at + 8);
        if (at > META_SUM) return false;
    }
    return at + 8 * (size_t)pg_u16(m + 42) <= META_SUM;
}

/* The newest valid meta page into m; false if there is none. */
static bool newest_meta(Pager *p, uint8_t *m) {
    const uint8_t *map = segment(p, 0);
    if (!map) return false;
    uint64_t g0 = pg_u64(map + 16), g1 = pg_u64(map + PAGE_SIZE + 16);
    int s = g1 > g0;
    for (int k = 0; k < 2; k++, s ^= 1) {
        /* (a commit may be writing the page right now: the copy's checksum
         * tells; the other page is then still the newest) */
        memcpy(m, map + (size_t)s * PAGE_SIZE, PAGE_SIZE);
        if (!meta_ok(m)) continue;
        /* (the commit's pages were written before its meta page) */
#ifndef __SANITIZE_THREAD__ /* (which does not know fences) */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
        return true;
    }
    return false;
}

bool pager_newer(const Pager *p, uint64_t gen) {
    const uint64_t *a = (const uint64_t *)(const void *)(p->seg[0] + 16);
    const uint64_t *b = (const uint64_t *)(const void *)(p->seg[0] + PAGE_SIZE + 16);
    uint64_t g0 = __atomic_load_n(a, __ATOMIC_ACQUIRE), g1 = __atomic_load_n(b, __ATOMIC_ACQUIRE);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
    g0 = __builtin_bswap64(g0), g1 = __builtin_bswap64(g1);
#endif
    return g0 > gen || g1 > gen;
}

static bool file_covers(Pager *p, uint32_t pages) {
    struct stat st;
    return fstat(p->fd, &st) == 0 && st.st_size >= page_off(pages);
}

/* v = the generation of meta page m (its pages must be pinned or safe). */
static bool view_from(Pager *p, const uint8_t *m, PagerView *v) {
    uint64_t gen = pg_u64(m + 16);
    if (v->gen == gen) return true;
    uint32_t len = pg_u32(m + 32), chain = pg_u32(m + 28), count = pg_u32(m + 24);
    if (count > __atomic_load_n(&p->limit, __ATOMIC_RELAXED)) {
        if (!file_covers(p, count)) return false; /* cut off: mapped pages would fault */
        raise_limit(p, count);
    }
    uint8_t *root = len ? xmalloc(len) : NULL;
    bool ok = true;
    if (chain) ok = len <= (uint64_t)count * PAGE_SIZE && pager_read_chain(p, chain, root, len);
    else if (len) memcpy(root, m + META_BODY, len);
    if (!ok) {
        free(root);
        return false;
    }
    free(v->root);
    *v = (PagerView){gen, count, root, len};
    return true;
}

void pager_view_free(PagerView *v) {
    free(v->root);
    memset(v, 0, sizeof *v);
}

static bool pin(Pager *p, uint64_t gen) {
    pthread_mutex_lock(&p->mu);
    size_t i = 0;
    while (i < p->pins.len && p->pins.items[i].gen != gen) i++;
    bool ok = true;
    if (i < p->pins.len) {
        p->pins.items[i].n++;
    } else if ((ok = p->writer || fl_reader_add(p->fd, gen))) {
        vec_push(&p->pins, ((Pin){gen, 1, !p->writer}));
    }
    pthread_mutex_unlock(&p->mu);
    return ok;
}

void pager_unpin(Pager *p, uint64_t gen) {
    pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < p->pins.len; i++) {
        if (p->pins.items[i].gen != gen) continue;
        if (--p->pins.items[i].n == 0) {
            if (p->pins.items[i].told) fl_reader_remove(p->fd, gen);
            p->pins.items[i] = p->pins.items[--p->pins.len];
        }
        break;
    }
    pthread_mutex_unlock(&p->mu);
}

bool pager_pin_gen(Pager *p, uint64_t gen) { return pin(p, gen); }

bool pager_pin_newest(Pager *p, PagerView *v) {
    uint8_t m[PAGE_SIZE];
    for (int tries = 0; tries < 1000; tries++) {
        if (v->gen && !pager_newer(p, v->gen)) {
            /* (as below: pinned first, then still the newest) */
            if (!pin(p, v->gen)) return false;
            if (!pager_newer(p, v->gen)) return true;
            pager_unpin(p, v->gen);
        }
        if (!newest_meta(p, m)) continue;
        uint64_t gen = pg_u64(m + 16);
        if (!pin(p, gen)) return false;
        /* a commit that finished between the read and the pin may let the
         * one after it reuse this generation's pages: look again */
        uint8_t m2[PAGE_SIZE];
        if (newest_meta(p, m2) && pg_u64(m2 + 16) == gen) {
            if (view_from(p, m, v)) return true;
            pager_unpin(p, gen);
            return false;
        }
        pager_unpin(p, gen);
    }
    return false;
}

bool pager_read_newest(Pager *p, PagerView *v) {
    uint8_t m[PAGE_SIZE];
    if (v->gen && !pager_newer(p, v->gen)) return true;
    return newest_meta(p, m) && view_from(p, m, v);
}

bool pager_lock(Pager *p, int timeout_ms) {
    bool got = fl_wait(p->fd, FL_WRITE, true, timeout_ms);
    for (int i = 0; i < 10 && !got && fl_aside(p->fd); i++) got = fl_wait(p->fd, FL_WRITE, true, 1000);
    /* (it may have been given up between the two looks) */
    if (!got && !fl_try(p->fd, FL_WRITE, true)) return false;
    pthread_mutex_lock(&p->mu);
    p->writer = true;
    pthread_mutex_unlock(&p->mu);
    return true;
}

bool pager_lock_aside(Pager *p) {
    if (pager_lock_wanted(p) || !fl_try(p->fd, FL_ASIDE, true)) return false;
    p->aside = fl_try(p->fd, FL_WRITE, true) && pager_lock(p, 0); /* (it has the lock then) */
    if (!p->aside) fl_release(p->fd, FL_ASIDE);
    return p->aside;
}

void pager_unlock(Pager *p) {
    pthread_mutex_lock(&p->mu);
    p->writer = false;
    for (size_t i = 0; i < p->pins.len; i++) {
        Pin *x = &p->pins.items[i];
        if (!x->told) x->told = fl_reader_add(p->fd, x->gen);
    }
    pthread_mutex_unlock(&p->mu);
    fl_release(p->fd, FL_WRITE);
    if (p->aside) fl_release(p->fd, FL_ASIDE);
    p->aside = false;
}

bool pager_lock_wanted(Pager *p) { return fl_write_wanted(p->fd); }

/* ---- open ---- */

/* The pages a one-sync commit wrote are all on disk as written. */
static bool meta_pages_ok(Pager *p, const uint8_t *m) {
    size_t at = META_BODY + (pg_u32(m + 28) ? 0 : pg_u32(m + 32));
    for (int g = pg_u16(m + 40); g > 0; g--) at += 12 + 4 * (size_t)pg_u32(m + at + 8);
    uint8_t buf[PAGE_SIZE];
    for (int n = pg_u16(m + 42); n > 0; n--, at += 8) {
        PageNo no = pg_u32(m + at);
        if (no < 2 || no >= pg_u32(m + 24)) return false;
        if (!full_pread(p->fd, buf, PAGE_SIZE, page_off(no))) return false;
        if (page_sum(buf) != pg_u32(m + at + 4)) return false;
    }
    return true;
}

/* A new file's directory entry must be durable too. */
static void sync_dir(const char *path) {
    char *copy = xstrndup(path, strlen(path));
    int dfd = open(dirname(copy), O_RDONLY);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    free(copy);
}

static void meta_finish(uint8_t *m) { pg_put_u64(m + META_SUM, block_sum(m, META_SUM)); }

static void meta_head(uint8_t *m, uint64_t gen, uint32_t count) {
    memset(m, 0, PAGE_SIZE);
    memcpy(m, MAGIC, 8);
    pg_put_u32(m + 8, FORMAT_VERSION);
    pg_put_u32(m + 12, PAGE_SIZE);
    pg_put_u64(m + 16, gen);
    pg_put_u32(m + 24, count);
}

/* A new file: both meta pages, generation 1 (empty) in its slot. */
static bool create(Pager *p, const char *path) {
    uint8_t m[2 * PAGE_SIZE] = {0};
    meta_head(m + PAGE_SIZE, 1, 2);
    meta_finish(m + PAGE_SIZE);
    if (!full_pwrite(p->fd, m, sizeof m, 0) || file_sync(p->fd) != 0) return false;
    sync_dir(path);
    return true;
}

/* First opener (nobody else has the file open): the newest commit synced
 * once; if its pages did not all reach the disk (power lost), it never
 * finished (its line was not printed) and the older meta, synced before
 * it began, is the image. A lone valid meta is used as it is: there is
 * nothing older to fall back to. */
static void recover(Pager *p) {
    uint8_t m[2][PAGE_SIZE] = {{0}};
    bool ok[2];
    for (int s = 0; s < 2; s++) {
        ok[s] = full_pread(p->fd, m[s], PAGE_SIZE, page_off((PageNo)s)) && meta_ok(m[s]);
    }
    if (!ok[0] && !ok[1]) return;
    int s;
    if (ok[0] && ok[1]) {
        s = pg_u64(m[1] + 16) > pg_u64(m[0] + 16);
        if (meta_pages_ok(p, m[s])) return;
    } else {
        s = ok[0]; /* a torn meta page */
        if (pg_u64(m[s] + 16) == 0) return;
    }
    /* forget it, so that pages written later cannot complete it */
    uint8_t zero[PAGE_SIZE] = {0};
    if (full_pwrite(p->fd, zero, PAGE_SIZE, page_off((PageNo)s))) file_sync(p->fd);
}

static bool open_error(char *errbuf, size_t errlen, const char *what, const char *path) {
    snprintf(errbuf, errlen, "cannot %s %s: %s", what, path, strerror(errno));
    return false;
}

static bool open_shared(Pager *p, const char *path, char *errbuf, size_t errlen) {
    for (int tries = 0;; tries++) {
        struct stat st;
        bool alone = fl_try(p->fd, FL_OPEN, true);
        if (!alone && !fl_wait(p->fd, FL_OPEN, false, 10000)) return open_error(errbuf, errlen, "lock", path);
        if (fstat(p->fd, &st) != 0) return open_error(errbuf, errlen, "read", path);
        if (alone) {
            if (st.st_size == 0) {
                if (!create(p, path)) return open_error(errbuf, errlen, "write", path);
            } else {
                recover(p);
            }
            if (!fl_wait(p->fd, FL_OPEN, false, 10000)) return open_error(errbuf, errlen, "lock", path);
            return true;
        }
        if (st.st_size > 0 || tries == 100) return true;
        /* the process creating it died before it wrote anything */
        fl_release(p->fd, FL_OPEN);
        usleep(1000);
    }
}

Pager *pager_open(const char *path, char *errbuf, size_t errlen) {
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        open_error(errbuf, errlen, "open", path);
        return NULL;
    }
    Pager *p = xcalloc(1, sizeof(Pager));
    p->fd = fd;
    pthread_mutex_init(&p->mu, NULL);
    struct stat st;
    if (fstat(fd, &st) == 0 && !S_ISREG(st.st_mode)) {
        snprintf(errbuf, errlen, "%s is not a minidb database", path);
        pager_close(p);
        return NULL;
    }
    if (!open_shared(p, path, errbuf, errlen)) {
        pager_close(p);
        return NULL;
    }
    uint8_t m[PAGE_SIZE];
    if (!file_covers(p, 2) || !newest_meta(p, m)) {
        bool old = full_pread(fd, m, 12, 0) && memcmp(m, MAGIC, 8) == 0;
        snprintf(errbuf, errlen, "%s is not a minidb database%s", path, old ? " of this version" : "");
        pager_close(p);
        return NULL;
    }
    return p;
}

void pager_close(Pager *p) {
    if (!p) return;
    for (size_t s = 0; s < SEGS; s++) {
        if (p->seg[s]) munmap(p->seg[s], (size_t)1 << SEG_BITS);
    }
    close(p->fd); /* (drops all locks) */
    vec_free(&p->pins);
    vec_free(&p->waiting);
    vec_free(&p->ready);
    vec_free(&p->freed);
    free(p->pend);
    free(p->pend_no);
    free(p->pend_slot);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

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
        if (!newest_meta(p, copy) || pg_u64(copy + 16) != v->gen) return false;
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
    return n >= 2 && n < p->next_count ? mapped(p, n) : NULL;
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
                ok = full_pwrite(p->fd, iov[m].iov_base, PAGE_SIZE, page_off(first + (PageNo)m));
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
    meta_head(m, p->next_gen, p->next_count);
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
            pg_put_u32(m + at + 4, page_sum(b));
            at += 8, n++;
        }
        pg_put_u16(m + 42, (uint16_t)n);
        *listed = true;
    }
    meta_finish(m);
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
    if (!full_pwrite(p->fd, p->meta, PAGE_SIZE, at) || file_sync(p->fd) != 0) {
        /* others may have seen it, but it is not safe on disk: withdraw it */
        uint8_t zero[PAGE_SIZE] = {0};
        if (full_pwrite(p->fd, zero, PAGE_SIZE, at)) file_sync(p->fd);
        return false;
    }
    p->synced = p->meta_gen = p->next_gen;
    p->running = false;
    raise_limit(p, p->next_count);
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
    if (!newest_meta(p, m) || !pager_begin(p, v)) {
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
