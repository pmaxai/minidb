#include "pager.h"

#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static const char MAGIC[8] = {'m', 'i', 'n', 'i', 'd', 'b', 0, 1};
#define FORMAT_VERSION 1
#define META_CHECKSUM_OFF (PAGE_SIZE - 8)
/* Meta page: the pages the commit wrote, with their checksums (u32 count
 * at META_LIST_OFF, then u32 page + u64 sum each). A commit that fits
 * the list needs one sync: data and meta reach the disk in any order,
 * and at open a meta whose pages do not match is a commit that never
 * finished (docs/STORAGE.md). Count 0: nothing to check. */
#define META_LIST_OFF 32
#define META_LIST_MAX ((META_CHECKSUM_OFF - META_LIST_OFF - 4) / 12)

typedef struct {
    PageNo no;
    uint64_t sum;
} Written;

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
    /* pages the running commit wrote and still uses, with checksums;
     * written_over: more than META_LIST_MAX (the commit syncs twice) */
    VEC(Written) written;
    bool written_over;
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
    /* writes of the running commit, kept until the commit (or until
     * PEND_MAX are waiting) and then written in page order, each run of
     * consecutive pages with one pwritev: a 1000-vector INSERT wrote ~400
     * pages one pwrite at a time */
    uint8_t *pend;         /* PEND_MAX pages */
    PageNo *pend_no;       /* page in each slot */
    size_t npend;
    uint32_t *pend_at;     /* per page number: slot + 1, 0 = not waiting */
    size_t pend_cap;
};

enum { PEND_MAX = 1024 };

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

/* Checksum of a page for the meta list: four multiply-rotate lanes over
 * 8-byte words (a torn or missing page write changes it). */
static uint64_t page_sum(const uint8_t *b) {
    const uint64_t K = 0x9E3779B97F4A7C15ULL;
    uint64_t h[4] = {1, 2, 3, 4};
    for (size_t i = 0; i < PAGE_SIZE; i += 32) {
        for (int j = 0; j < 4; j++) {
            uint64_t w;
            memcpy(&w, b + i + 8 * (size_t)j, 8);
            h[j] = (h[j] ^ w) * K;
            h[j] ^= h[j] >> 31;
        }
    }
    uint64_t r = 0;
    for (int j = 0; j < 4; j++) r = (r ^ h[j]) * K + (uint64_t)j;
    return r ^ (r >> 29);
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

/* list: the pages to check at open (NULL or n 0: none). */
static bool write_meta(Pager *p, int slot, uint64_t gen, uint32_t count, PageNo root,
                       const Written *list, size_t n) {
    uint8_t m[PAGE_SIZE] = {0};
    memcpy(m, MAGIC, 8);
    put_u32(m + 8, FORMAT_VERSION);
    put_u32(m + 12, PAGE_SIZE);
    put_u64(m + 16, gen);
    put_u32(m + 24, count);
    put_u32(m + 28, root);
    put_u32(m + META_LIST_OFF, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        uint8_t *e = m + META_LIST_OFF + 4 + 12 * i;
        put_u32(e, list[i].no);
        put_u64(e + 4, list[i].sum);
    }
    put_u64(m + META_CHECKSUM_OFF, fnv1a(m, META_CHECKSUM_OFF));
    return full_pwrite(p->fd, m, PAGE_SIZE, (off_t)slot * PAGE_SIZE);
}

typedef struct {
    uint64_t gen;
    uint32_t count;
    PageNo root;
    uint8_t m[PAGE_SIZE];
} Meta;

/* Reads meta page slot; false if it is missing or torn. */
static bool read_meta(Pager *p, int slot, Meta *mt) {
    uint8_t *m = mt->m;
    if (!full_pread(p->fd, m, PAGE_SIZE, (off_t)slot * PAGE_SIZE)) return false;
    if (memcmp(m, MAGIC, 8) != 0 || get_u32(m + 8) != FORMAT_VERSION || get_u32(m + 12) != PAGE_SIZE) return false;
    if (get_u64(m + META_CHECKSUM_OFF) != fnv1a(m, META_CHECKSUM_OFF)) return false;
    mt->gen = get_u64(m + 16);
    mt->count = get_u32(m + 24);
    mt->root = get_u32(m + 28);
    return mt->count >= 2 && mt->root < mt->count && get_u32(m + META_LIST_OFF) <= META_LIST_MAX;
}

/* The pages a one-sync commit wrote are all on disk as written. */
static bool meta_pages_ok(Pager *p, const Meta *mt) {
    uint32_t n = get_u32(mt->m + META_LIST_OFF);
    uint8_t buf[PAGE_SIZE];
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = mt->m + META_LIST_OFF + 4 + 12 * (size_t)i;
        PageNo no = get_u32(e);
        if (no < 2 || no >= mt->count) return false;
        if (!full_pread(p->fd, buf, PAGE_SIZE, (off_t)no * PAGE_SIZE)) return false;
        if (page_sum(buf) != get_u64(e + 4)) return false;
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
        if (!write_meta(p, 0, 1, 2, 0, NULL, 0) || file_sync(fd) != 0) {
            snprintf(errbuf, errlen, "cannot write %s: %s", path, strerror(errno));
            pager_close(p);
            return NULL;
        }
        sync_dir(path);
        p->slot = 0, p->gen = 1, p->page_count = 2, p->root = 0;
    } else {
        Meta *mt = xmalloc(2 * sizeof(Meta));
        bool ok[2] = {read_meta(p, 0, &mt[0]), read_meta(p, 1, &mt[1])};
        if (!ok[0] && !ok[1]) {
            snprintf(errbuf, errlen, "%s is not a minidb database", path);
            free(mt);
            pager_close(p);
            return NULL;
        }
        int s = ok[0] && (!ok[1] || mt[0].gen > mt[1].gen) ? 0 : 1;
        /* the newest commit synced once: if its pages did not all reach
         * the disk, it never finished (its line was not printed) and the
         * older meta, synced before it began, is the image. A lone valid
         * meta is used as it is (there is nothing older to fall back to;
         * the loader reports damaged pages). */
        if (ok[s ^ 1] && !meta_pages_ok(p, &mt[s])) {
            /* forget it, so pages written later cannot complete it */
            uint8_t zero[PAGE_SIZE] = {0};
            if (full_pwrite(fd, zero, PAGE_SIZE, (off_t)s * PAGE_SIZE)) file_sync(fd);
            s ^= 1;
        }
        p->slot = s, p->gen = mt[s].gen, p->page_count = mt[s].count, p->root = mt[s].root;
        free(mt);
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
    vec_free(&p->written);
    free(p->pend);
    free(p->pend_no);
    free(p->pend_at);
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
    if (n < p->pend_cap && p->pend_at[n]) {
        memcpy(buf, p->pend + (size_t)(p->pend_at[n] - 1) * PAGE_SIZE, PAGE_SIZE);
        return true;
    }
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
            /* not listed in the meta: the next commit may reuse it, and
             * a crash then must not fail this commit's check */
            for (size_t j = 0; j < p->written.len; j++) {
                if (p->written.items[j].no == n) {
                    p->written.items[j] = p->written.items[--p->written.len];
                    break;
                }
            }
            return;
        }
    }
    if (may_free(p, n)) vec_push(&p->freed, n);
}

static void note_written(Pager *p, PageNo n, const uint8_t *buf) {
    if (p->written_over) return;
    uint64_t sum = page_sum(buf);
    for (size_t i = 0; i < p->written.len; i++) {
        if (p->written.items[i].no == n) {
            p->written.items[i].sum = sum;
            return;
        }
    }
    if (p->written.len == META_LIST_MAX) {
        p->written_over = true;
        p->written.len = 0;
        return;
    }
    Written w = {n, sum};
    vec_push(&p->written, w);
}

static int by_page(const void *a, const void *b, void *ctx) {
    const PageNo *no = ctx;
    PageNo x = no[*(const uint32_t *)a], y = no[*(const uint32_t *)b];
    return (x > y) - (x < y);
}

/* Writes the waiting pages in page order, runs of consecutive pages with
 * one pwritev each. */
static bool flush_pending(Pager *p) {
    if (!p->npend) return true;
    uint32_t *ord = xmalloc(sizeof(uint32_t) * p->npend);
    for (size_t i = 0; i < p->npend; i++) ord[i] = (uint32_t)i;
    sort_with(ord, p->npend, sizeof *ord, by_page, p->pend_no);
    bool ok = true;
    struct iovec iov[64];
    for (size_t i = 0; i < p->npend && ok;) {
        size_t j = i;
        int k = 0;
        PageNo first = p->pend_no[ord[i]];
        while (j < p->npend && k < 64 && p->pend_no[ord[j]] == first + (PageNo)k) {
            iov[k].iov_base = p->pend + (size_t)ord[j] * PAGE_SIZE;
            iov[k].iov_len = PAGE_SIZE;
            j++, k++;
        }
        /* (a short write: the rest page by page) */
        ssize_t w;
        do w = pwritev(p->fd, iov, k, (off_t)first * PAGE_SIZE);
        while (w < 0 && errno == EINTR);
        if (w != (ssize_t)k * PAGE_SIZE) {
            for (int m = (int)(w > 0 ? w / PAGE_SIZE : 0); m < k && ok; m++) {
                ok = full_pwrite(p->fd, iov[m].iov_base, PAGE_SIZE, (off_t)(first + (PageNo)m) * PAGE_SIZE);
            }
        }
        i = j;
    }
    free(ord);
    for (size_t i = 0; i < p->npend; i++) p->pend_at[p->pend_no[i]] = 0;
    p->npend = 0;
    return ok;
}

static void drop_pending(Pager *p) {
    for (size_t i = 0; i < p->npend; i++) {
        PageNo n = p->pend_no[i];
        p->pend_at[n] = 0;
        size_t s = n % CACHE_SLOTS;
        if (p->cache && p->cache_no[s] == n) p->cache_no[s] = 0; /* never reached the file */
    }
    p->npend = 0;
}

bool pager_write(Pager *p, PageNo n, const uint8_t *buf) {
    if (n < 2 || n >= p->next_count) return false;
    if (n >= p->ra_first && n < p->ra_first + p->ra_n) p->ra_n = 0;
    if (n >= p->pend_cap) {
        size_t cap = p->pend_cap ? p->pend_cap : 4096;
        while (cap <= n) cap *= 2;
        p->pend_at = xrealloc(p->pend_at, sizeof(uint32_t) * cap);
        memset(p->pend_at + p->pend_cap, 0, sizeof(uint32_t) * (cap - p->pend_cap));
        p->pend_cap = cap;
    }
    if (!p->pend_at[n]) {
        if (p->npend == PEND_MAX && !flush_pending(p)) return false;
        if (!p->pend) {
            p->pend = xmalloc((size_t)PEND_MAX * PAGE_SIZE);
            p->pend_no = xmalloc(sizeof(PageNo) * PEND_MAX);
        }
        p->pend_no[p->npend] = n;
        p->pend_at[n] = (uint32_t)++p->npend;
    }
    memcpy(p->pend + (size_t)(p->pend_at[n] - 1) * PAGE_SIZE, buf, PAGE_SIZE);
    cache_put(p, n, buf);
    note_written(p, n, buf);
    return true;
}

static void written_reset(Pager *p) {
    p->written.len = 0;
    p->written_over = false;
}

bool pager_commit(Pager *p, PageNo root) {
    int slot = p->slot ^ 1;
    /* one sync when the meta lists every page written (checked at open),
     * else data first, then the meta */
    bool listed = !p->written_over;
    if (!flush_pending(p)) return false;
    if (!listed && file_sync(p->fd) != 0) return false;
    if (!write_meta(p, slot, p->gen + 1, p->next_count, root, listed ? p->written.items : NULL,
                    listed ? p->written.len : 0))
        return false;
    if (file_sync(p->fd) != 0) return false;
    p->slot = slot;
    p->gen++;
    p->root = root;
    p->page_count = p->next_count;
    for (size_t i = 0; i < p->freed.len; i++) vec_push(&p->free_now, p->freed.items[i]);
    p->freed.len = 0;
    p->allocated.len = 0;
    written_reset(p);
    return true;
}

void pager_rollback(Pager *p) {
    written_reset(p);
    drop_pending(p);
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
