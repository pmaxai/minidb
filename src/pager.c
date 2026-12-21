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

#include "pager_int.h"

static const char MAGIC[8] = {'m', 'i', 'n', 'i', 'd', 'b', 0, 1};


void pg_init(uint8_t *p, int type, uint32_t count, uint32_t aux, uint64_t gen) {
    memset(p, 0, PAGE_SIZE);
    p[0] = (uint8_t)type;
    pg_put_u16(p + 2, (uint16_t)count);
    pg_put_u32(p + 4, aux);
    pg_put_u64(p + 8, gen);
}

/* Four multiply-rotate lanes over 8-byte words (a torn or missing page
 * write changes it); n is a multiple of 8. */
uint64_t pager_block_sum(const uint8_t *b, size_t n) {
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

uint32_t pager_page_sum(const uint8_t *b) { return (uint32_t)pager_block_sum(b, PAGE_SIZE); }

static bool pager_full_pread(int fd, uint8_t *buf, size_t n, off_t off) {
    while (n) {
        ssize_t r = pread(fd, buf, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        buf += r, n -= (size_t)r, off += r;
    }
    return true;
}

bool pager_full_pwrite(int fd, const uint8_t *buf, size_t n, off_t off) {
    while (n) {
        ssize_t r = pwrite(fd, buf, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        buf += r, n -= (size_t)r, off += r;
    }
    return true;
}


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

const uint8_t *pager_mapped(Pager *p, PageNo n) {
    uint8_t *m = segment(p, n / SEG_PAGES);
    return m ? m + (size_t)(n % SEG_PAGES) * PAGE_SIZE : NULL;
}

/* (Numbers past the file's end come from damaged pages: reading there
 * would fault.) */
const uint8_t *pager_page(Pager *p, PageNo n) {
    return n >= 2 && n < __atomic_load_n(&p->limit, __ATOMIC_RELAXED) ? pager_mapped(p, n) : NULL;
}

void pager_raise_limit(Pager *p, uint32_t count) {
    uint32_t old = __atomic_load_n(&p->limit, __ATOMIC_RELAXED);
    while (count > old && !__atomic_compare_exchange_n(&p->limit, &old, count, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

/* ---- meta pages ---- */


/* Checks a meta page copied to m. */
static bool meta_ok(const uint8_t *m) {
    if (memcmp(m, MAGIC, 8) != 0 || pg_u32(m + 8) != FORMAT_VERSION || pg_u32(m + 12) != PAGE_SIZE) return false;
    if (pg_u64(m + META_SUM) != pager_block_sum(m, META_SUM)) return false;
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
bool pager_newest_meta(Pager *p, uint8_t *m) {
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
        pager_raise_limit(p, count);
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
        if (!pager_newest_meta(p, m)) continue;
        uint64_t gen = pg_u64(m + 16);
        if (!pin(p, gen)) return false;
        /* a commit that finished between the read and the pin may let the
         * one after it reuse this generation's pages: look again */
        uint8_t m2[PAGE_SIZE];
        if (pager_newest_meta(p, m2) && pg_u64(m2 + 16) == gen) {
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
    return pager_newest_meta(p, m) && view_from(p, m, v);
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
        if (!pager_full_pread(p->fd, buf, PAGE_SIZE, page_off(no))) return false;
        if (pager_page_sum(buf) != pg_u32(m + at + 4)) return false;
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

void pager_meta_finish(uint8_t *m) { pg_put_u64(m + META_SUM, pager_block_sum(m, META_SUM)); }

void pager_meta_head(uint8_t *m, uint64_t gen, uint32_t count) {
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
    pager_meta_head(m + PAGE_SIZE, 1, 2);
    pager_meta_finish(m + PAGE_SIZE);
    if (!pager_full_pwrite(p->fd, m, sizeof m, 0) || file_sync(p->fd) != 0) return false;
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
        ok[s] = pager_full_pread(p->fd, m[s], PAGE_SIZE, page_off((PageNo)s)) && meta_ok(m[s]);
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
    if (pager_full_pwrite(p->fd, zero, PAGE_SIZE, page_off((PageNo)s))) file_sync(p->fd);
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
    if (!file_covers(p, 2) || !pager_newest_meta(p, m)) {
        bool old = pager_full_pread(fd, m, 12, 0) && memcmp(m, MAGIC, 8) == 0;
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

