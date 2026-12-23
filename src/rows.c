#include "rows.h"

#include "bigmem.h"

#include <pthread.h>
#include <string.h>

typedef struct RowBuf {
    int users;             /* tables whose rows.items is this array */
    int holders;           /* users + RowBufs copied from this one */
    struct RowBuf *parent; /* keeps the rows it was copied with alive */
    Row **items;           /* … as is its gap (Table.rows_gap) */
    size_t gap;
    size_t cap, used;      /* room; rows filled in by the version that saw most */
    /* without a parent the array holds a reference per row in it; with
     * one, only the rows in own are this one's */
    VEC(Row *) own;
    size_t chain_own;      /* own rows here and up the chain */
    int depth;
    const Table *tail;     /* the only table that sees the last rows, if known */
    size_t tail_from;      /* … from this position on */
} RowBuf;

enum { MAX_DEPTH = 64 };

/* users, holders and the chain (tables are freed by any thread). */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

/* The memory of an array with a gap at its beginning. */
static void items_free(Row **items, size_t gap) { mem_free(items ? items - gap : NULL); }

static RowBuf *buf_new(Row **items, size_t used, size_t cap, size_t gap) {
    RowBuf *b = xcalloc(1, sizeof *b);
    b->users = b->holders = 1;
    b->items = items;
    b->used = used;
    b->cap = cap;
    b->gap = gap;
    return b;
}

static void buf_destroy(RowBuf *b) {
    if (b->parent) {
        for (size_t i = 0; i < b->own.len; i++) row_unref(b->own.items[i]);
        vec_free(&b->own);
    } else {
        for (size_t i = 0; i < b->used; i++) row_unref(b->items[i]);
    }
    items_free(b->items, b->gap);
    free(b);
}

/* One table stops using b; frees what nobody needs any more. */
static void buf_release(RowBuf *b, const Table *t) {
    VEC(RowBuf *) dead = {0};
    Row **items = NULL, **tail = NULL;
    size_t ntail = 0, gap = b->gap;
    pthread_mutex_lock(&mu);
    if (b->tail == t && b->holders > 1) { /* rows only t saw (rolled back): the place is free again */
        ntail = b->used - b->tail_from;
        tail = xmalloc(sizeof(Row *) * (ntail + 1));
        memcpy(tail, b->items + b->tail_from, sizeof(Row *) * ntail);
        b->used = b->tail_from;
        if (b->parent) b->own.len -= ntail; /* (appended last) */
    }
    if (b->tail == t) b->tail = NULL;
    b->users--;
    b->holders--;
    if (!b->users && b->holders && b->parent) { /* only its own rows are still needed */
        items = b->items;
        b->items = NULL;
    }
    while (b && !b->holders) {
        RowBuf *p = b->parent;
        vec_push(&dead, b);
        if (p) p->holders--;
        b = p;
    }
    pthread_mutex_unlock(&mu);
    items_free(items, gap);
    for (size_t i = 0; i < ntail; i++) row_unref(tail[i]);
    free(tail);
    for (size_t i = 0; i < dead.len; i++) buf_destroy(dead.items[i]);
    vec_free(&dead);
}

void rows_share(Table *from, Table *to) {
    if (!from->rows.len) return;
    pthread_mutex_lock(&mu);
    if (!from->rb) from->rb = buf_new(from->rows.items, from->rows.len, from->rows.cap, from->rows_gap);
    RowBuf *b = from->rb;
    if (b->holders == 1 && b->parent) b->used = from->rows.len; /* (rows may have been removed) */
    b->users++;
    b->holders++;
    b->tail = NULL;
    pthread_mutex_unlock(&mu);
    to->rb = b;
    to->rows.items = b->items;
    to->rows.len = from->rows.len;
    to->rows.cap = b->cap;
    to->rows_gap = b->gap;
}

/* An array of t's own with room for cap rows. */
static void rows_fork(Table *t, size_t cap) {
    RowBuf *b = t->rb;
    size_t n = t->rows.len;
    if (cap < n) cap = n;
    Row **items = mem_alloc(sizeof(Row *) * (cap + 1));
    if (n) memcpy(items, t->rows.items, sizeof(Row *) * n);
    if (b->depth >= MAX_DEPTH || b->chain_own > n / 2 + 1024) {
        for (size_t i = 0; i < n; i++) {
            if (i + 16 < n) __builtin_prefetch(items[i + 16], 1);
            row_ref(items[i]);
        }
        buf_release(b, t);
        t->rb = NULL;
    } else {
        RowBuf *f = buf_new(items, n, cap, 0);
        f->parent = b;
        f->depth = b->depth + 1;
        f->chain_own = b->chain_own;
        pthread_mutex_lock(&mu);
        b->holders++;
        if (b->tail == t) b->tail = NULL; /* (its last rows stay: f has them) */
        pthread_mutex_unlock(&mu);
        buf_release(b, t);
        t->rb = f;
    }
    t->rows.items = items;
    t->rows.cap = cap;
    t->rows_gap = 0;
}

/* Is the array t's alone? */
static bool exclusive(const RowBuf *b) {
    pthread_mutex_lock(&mu);
    bool only = b->users == 1 && b->holders == 1;
    pthread_mutex_unlock(&mu);
    return only;
}

void rows_writable(Table *t) {
    RowBuf *b = t->rb;
    if (!b) return;
    if (!exclusive(b)) {
        rows_fork(t, t->rows.len + t->rows.len / 8);
        return;
    }
    if (b->parent) return;
    /* the last version left: as if it had never been shared */
    for (size_t i = t->rows.len; i < b->used; i++) row_unref(b->items[i]);
    t->rows.cap = b->cap;
    t->rb = NULL;
    free(b);
}

void rows_put(Table *t, Row *r) {
    RowBuf *b = t->rb;
    if (!b) return;
    vec_push(&b->own, r);
    b->chain_own++;
}

void rows_gone(Table *t, Row *r) {
    if (!t->rb) row_unref(r);
}

/* t's array (its own) is somewhere else, or begins elsewhere. */
static void items_moved(Table *t) {
    if (!t->rb) return;
    t->rb->items = t->rows.items;
    t->rb->cap = t->rows.cap;
    t->rb->gap = t->rows_gap;
}

void rows_reserve(Table *t, size_t n) {
    if (n <= t->rows.cap) return;
    if (t->rows_gap) { /* used again (more is taken if it is no room for long) */
        t->rows.items -= t->rows_gap;
        t->rows.cap += t->rows_gap;
        memmove(t->rows.items, t->rows.items + t->rows_gap, sizeof(Row *) * t->rows.len);
        t->rows_gap = 0;
        n += n / 8;
    }
    if (n > t->rows.cap) big_vec_reserve(&t->rows, n);
    items_moved(t);
}

void rows_remove(Table *t, const size_t *pos, size_t n) {
    if (!n) return;
    Row **a = t->rows.items;
    const size_t len = t->rows.len;
    if (pos[n - 1] < len - pos[0]) { /* those before them move up */
        for (size_t k = n, to = pos[n - 1] + 1; k-- > 0;) {
            const size_t lo = k ? pos[k - 1] + 1 : 0, m = pos[k] - lo;
            to -= m;
            memmove(a + to, a + lo, sizeof *a * m);
        }
        t->rows.items += n;
        t->rows.cap -= n;
        t->rows_gap += n;
        items_moved(t);
    } else {
        size_t to = pos[0];
        for (size_t k = 0; k < n; k++) {
            const size_t lo = pos[k] + 1, m = (k + 1 < n ? pos[k + 1] : len) - lo;
            memmove(a + to, a + lo, sizeof *a * m);
            to += m;
        }
    }
    t->rows.len = len - n;
}

void rows_push(Table *t, Row *r) {
    RowBuf *b = t->rb;
    if (!b) {
        if (t->rows.len == t->rows.cap) rows_reserve(t, t->rows.len + 1);
        t->rows.items[t->rows.len++] = r;
        return;
    }
    if (b->used != t->rows.len || b->used == b->cap) {
        rows_writable(t); /* (a fork, or the array alone) */
        if (t->rows.len == t->rows.cap) {
            if (!t->rb || exclusive(t->rb)) rows_reserve(t, t->rows.len + t->rows.len / 2 + 16);
            else rows_fork(t, t->rows.len + t->rows.len / 2 + 16);
        }
        b = t->rb;
        if (!b) {
            t->rows.items[t->rows.len++] = r;
            return;
        }
        b->used = t->rows.len; /* (alone now; rows may have been removed) */
    }
    b->items[b->used] = r;
    if (b->parent) rows_put(t, r);
    if (b->tail != t) {
        pthread_mutex_lock(&mu);
        b->tail = t;
        b->tail_from = b->used;
        pthread_mutex_unlock(&mu);
    }
    b->used++;
    t->rows.len++;
}

void rows_free(Table *t) {
    if (t->rb) {
        buf_release(t->rb, t);
        t->rb = NULL;
    } else {
        for (size_t i = 0; i < t->rows.len; i++) row_unref(t->rows.items[i]);
        items_free(t->rows.items, t->rows_gap);
    }
    memset(&t->rows, 0, sizeof t->rows);
    t->rows_gap = 0;
}
