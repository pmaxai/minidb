#include "pager.h"

#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char MAGIC[8] = {'m', 'i', 'n', 'i', 'd', 'b', 0, 1};
#define FORMAT_VERSION 1
#define META_CHECKSUM_OFF (PAGE_SIZE - 8)

struct Pager {
    int fd;
    int slot;              /* meta page (0 or 1) of the current image */
    uint64_t gen;
    PageNo root;
    uint32_t page_count;   /* current image */
    uint32_t next_count;   /* running commit (appended pages included) */
    VEC(PageNo) free_now;  /* reusable in the running commit */
    VEC(PageNo) freed;     /* freed by the running commit */
    VEC(PageNo) allocated; /* allocated by the running commit */
    uint8_t *used;         /* while loading: page marks */
    bool keep;             /* pager_keep_pages: committed pages are not freed */
    /* page ownership (pager_set_owner): who allocated each page in this
     * session and when; pages of the opened image have owner 0 */
    uint32_t *owner;
    uint64_t *birth;
    size_t ocap;
    uint64_t seq;
    uint32_t cur_owner;
    uint64_t since;
    /* write-through page cache, direct-mapped by page number. Pages are
     * written only when allocated (copy-on-write), and every write goes
     * through here, so a cached page is always the file's content. */
    PageNo *cache_no;      /* page in each slot, 0 = empty */
    uint8_t *cache;        /* CACHE_SLOTS pages */
    /* read-ahead while loading (every page is read once, mostly in file
     * order): pages [ra_first, ra_first + ra_n) of the file */
    uint8_t *ra;
    PageNo ra_first;
    uint32_t ra_n;
};

enum { RA_PAGES = 64 };

enum { CACHE_SLOTS = 512 };

static void cache_put(Pager *p, PageNo n, const uint8_t *buf) {
    if (!p->cache) {
        p->cache_no = xcalloc(CACHE_SLOTS, sizeof *p->cache_no);
        p->cache = xmalloc((size_t)CACHE_SLOTS * PAGE_SIZE);
    }
    size_t s = n % CACHE_SLOTS;
    p->cache_no[s] = n;
    memcpy(p->cache + s * PAGE_SIZE, buf, PAGE_SIZE);
}

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static uint32_t get_u32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i);
    return v;
}
static uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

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

static bool write_meta(Pager *p, int slot, uint64_t gen, uint32_t count, PageNo root) {
    uint8_t m[PAGE_SIZE] = {0};
    memcpy(m, MAGIC, 8);
    put_u32(m + 8, FORMAT_VERSION);
    put_u32(m + 12, PAGE_SIZE);
    put_u64(m + 16, gen);
    put_u32(m + 24, count);
    put_u32(m + 28, root);
    put_u64(m + META_CHECKSUM_OFF, fnv1a(m, META_CHECKSUM_OFF));
    return full_pwrite(p->fd, m, PAGE_SIZE, (off_t)slot * PAGE_SIZE);
}

/* Reads meta page slot; false if it is missing or torn. */
static bool read_meta(Pager *p, int slot, uint64_t *gen, uint32_t *count, PageNo *root) {
    uint8_t m[PAGE_SIZE];
    if (!full_pread(p->fd, m, PAGE_SIZE, (off_t)slot * PAGE_SIZE)) return false;
    if (memcmp(m, MAGIC, 8) != 0 || get_u32(m + 8) != FORMAT_VERSION || get_u32(m + 12) != PAGE_SIZE) return false;
    if (get_u64(m + META_CHECKSUM_OFF) != fnv1a(m, META_CHECKSUM_OFF)) return false;
    *gen = get_u64(m + 16);
    *count = get_u32(m + 24);
    *root = get_u32(m + 28);
    return *count >= 2 && *root < *count;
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

Pager *pager_open(const char *path, char *errbuf, size_t errlen) {
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        snprintf(errbuf, errlen, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        snprintf(errbuf, errlen, "cannot read %s: %s", path, strerror(errno));
        close(fd);
        return NULL;
    }
    Pager *p = xcalloc(1, sizeof(Pager));
    p->fd = fd;
    if (st.st_size == 0) {
        /* new database: meta 0 with generation 1, meta 1 left invalid */
        if (!write_meta(p, 0, 1, 2, 0) || fdatasync(fd) != 0) {
            snprintf(errbuf, errlen, "cannot write %s: %s", path, strerror(errno));
            pager_close(p);
            return NULL;
        }
        sync_dir(path);
        p->slot = 0, p->gen = 1, p->page_count = 2, p->root = 0;
    } else {
        uint64_t g0 = 0, g1 = 0;
        uint32_t c0 = 0, c1 = 0;
        PageNo r0 = 0, r1 = 0;
        bool ok0 = read_meta(p, 0, &g0, &c0, &r0), ok1 = read_meta(p, 1, &g1, &c1, &r1);
        if (!ok0 && !ok1) {
            snprintf(errbuf, errlen, "%s is not a minidb database", path);
            pager_close(p);
            return NULL;
        }
        if (ok0 && (!ok1 || g0 > g1)) p->slot = 0, p->gen = g0, p->page_count = c0, p->root = r0;
        else p->slot = 1, p->gen = g1, p->page_count = c1, p->root = r1;
    }
    p->next_count = p->page_count;
    p->used = xcalloc(p->page_count + 1, 1);
    p->used[0] = p->used[1] = 1;
    return p;
}

void pager_close(Pager *p) {
    if (!p) return;
    if (p->fd >= 0) close(p->fd);
    vec_free(&p->free_now);
    vec_free(&p->freed);
    vec_free(&p->allocated);
    free(p->used);
    free(p->owner);
    free(p->birth);
    free(p->cache_no);
    free(p->cache);
    free(p->ra);
    free(p);
}

PageNo pager_root(const Pager *p) { return p->root; }
uint64_t pager_generation(const Pager *p) { return p->gen; }
uint32_t pager_page_count(const Pager *p) { return p->page_count; }

bool pager_read(Pager *p, PageNo n, uint8_t *buf) {
    if (n < 2 || n >= p->next_count) return false;
    size_t s = n % CACHE_SLOTS;
    if (p->cache && p->cache_no[s] == n) {
        memcpy(buf, p->cache + s * PAGE_SIZE, PAGE_SIZE);
        return true;
    }
    if (p->used) { /* loading or sweeping: read ahead, do not cache */
        if (!p->ra || n < p->ra_first || n >= p->ra_first + p->ra_n) {
            if (!p->ra) p->ra = xmalloc((size_t)RA_PAGES * PAGE_SIZE);
            uint32_t want = p->next_count - n < RA_PAGES ? p->next_count - n : RA_PAGES;
            ssize_t got;
            do got = pread(p->fd, p->ra, (size_t)want * PAGE_SIZE, (off_t)n * PAGE_SIZE);
            while (got < 0 && errno == EINTR);
            if (got < PAGE_SIZE) {
                p->ra_n = 0;
                return full_pread(p->fd, buf, PAGE_SIZE, (off_t)n * PAGE_SIZE);
            }
            p->ra_first = n;
            p->ra_n = (uint32_t)(got / PAGE_SIZE);
        }
        memcpy(buf, p->ra + (size_t)(n - p->ra_first) * PAGE_SIZE, PAGE_SIZE);
        return true;
    }
    if (!full_pread(p->fd, buf, PAGE_SIZE, (off_t)n * PAGE_SIZE)) return false;
    cache_put(p, n, buf);
    return true;
}

void pager_mark_used(Pager *p, PageNo n) {
    if (p->used && n < p->page_count) p->used[n] = 1;
}

void pager_sweep_begin(Pager *p) {
    p->ra_n = 0;
    free(p->used);
    p->used = xcalloc(p->page_count + 1, 1);
    p->used[0] = p->used[1] = 1;
}

void pager_sweep_abort(Pager *p) {
    free(p->used);
    p->used = NULL;
}

void pager_keep_pages(Pager *p, bool keep) { p->keep = keep; }

void pager_set_owner(Pager *p, uint32_t owner, uint64_t since) {
    p->cur_owner = owner;
    p->since = since;
}

uint64_t pager_seq(const Pager *p) { return p->seq; }

/* While pages are kept: only a page the current owner allocated after
 * since may be freed (no other branch can refer to it). */
static bool may_free(const Pager *p, PageNo n) {
    if (!p->keep) return true;
    return n < p->ocap && p->owner[n] != 0 && p->owner[n] == p->cur_owner && p->birth[n] > p->since;
}

void pager_load_done(Pager *p) {
    if (!p->used) return;
    p->free_now.len = 0;
    for (PageNo n = 2; n < p->page_count; n++) {
        if (!p->used[n]) vec_push(&p->free_now, n);
    }
    free(p->used);
    p->used = NULL;
    free(p->ra); /* commits may rewrite pages from now on */
    p->ra = NULL;
    p->ra_n = 0;
}

PageNo pager_alloc(Pager *p) {
    PageNo n = p->free_now.len ? p->free_now.items[--p->free_now.len] : p->next_count++;
    if (n >= p->ocap) {
        size_t cap = p->ocap ? p->ocap : 1024;
        while (cap <= n) cap *= 2;
        p->owner = xrealloc(p->owner, cap * sizeof *p->owner);
        p->birth = xrealloc(p->birth, cap * sizeof *p->birth);
        memset(p->owner + p->ocap, 0, (cap - p->ocap) * sizeof *p->owner);
        memset(p->birth + p->ocap, 0, (cap - p->ocap) * sizeof *p->birth);
        p->ocap = cap;
    }
    p->owner[n] = p->cur_owner;
    p->birth[n] = ++p->seq;
    vec_push(&p->allocated, n);
    return n;
}

void pager_free(Pager *p, PageNo n) {
    if (n < 2) return;
    /* a page allocated by this commit is not in the current image */
    for (size_t i = 0; i < p->allocated.len; i++) {
        if (p->allocated.items[i] == n) {
            p->allocated.items[i] = p->allocated.items[--p->allocated.len];
            vec_push(&p->free_now, n);
            return;
        }
    }
    if (may_free(p, n)) vec_push(&p->freed, n);
}

bool pager_write(Pager *p, PageNo n, const uint8_t *buf) {
    if (n < 2 || n >= p->next_count) return false;
    size_t s = n % CACHE_SLOTS;
    if (p->cache && p->cache_no[s] == n) p->cache_no[s] = 0; /* unknown until the write succeeds */
    if (n >= p->ra_first && n < p->ra_first + p->ra_n) p->ra_n = 0;
    if (!full_pwrite(p->fd, buf, PAGE_SIZE, (off_t)n * PAGE_SIZE)) return false;
    cache_put(p, n, buf);
    return true;
}

bool pager_commit(Pager *p, PageNo root) {
    int slot = p->slot ^ 1;
    if (fdatasync(p->fd) != 0) return false;
    if (!write_meta(p, slot, p->gen + 1, p->next_count, root)) return false;
    if (fdatasync(p->fd) != 0) return false;
    p->slot = slot;
    p->gen++;
    p->root = root;
    p->page_count = p->next_count;
    for (size_t i = 0; i < p->freed.len; i++) vec_push(&p->free_now, p->freed.items[i]);
    p->freed.len = 0;
    p->allocated.len = 0;
    return true;
}

void pager_rollback(Pager *p) {
    for (size_t i = 0; i < p->allocated.len; i++) {
        if (p->allocated.items[i] < p->page_count) vec_push(&p->free_now, p->allocated.items[i]);
    }
    p->allocated.len = 0;
    p->freed.len = 0;
    p->next_count = p->page_count;
    size_t o = 0; /* drop appended pages the commit freed again */
    for (size_t i = 0; i < p->free_now.len; i++) {
        if (p->free_now.items[i] < p->page_count) p->free_now.items[o++] = p->free_now.items[i];
    }
    p->free_now.len = o;
}
