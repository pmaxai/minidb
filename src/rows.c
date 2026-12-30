#include "rows.h"

#include "bigmem.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Where an array was written to: pieces of it, counted from its beginning
 * (its gap included). */
#ifndef ROW_PIECE /* (small_limits.sh makes these small) */
#define ROW_PIECE 512
#endif
#ifndef SPARE_MIN_ROWS /* the arrays of smaller tables are copied quickly */
#define SPARE_MIN_ROWS 8192
#endif
enum { PIECE = ROW_PIECE, MOST_PIECES = 64, SPARE_ROWS = SPARE_MIN_ROWS };
typedef struct Pieces {
    int n;
    bool wild; /* in more places, or not all are noted */
    uint32_t at[MOST_PIECES];
} Pieces;

/* An array that a version let go, kept for the next one: that is made in
 * it by copying the pieces in which the two differ, not all pointers. In
 * a run of small transactions two arrays take turns. */
typedef struct Spare {
    Row **mem;    /* its beginning (NULL: none) */
    size_t room;  /* rows */
    bool later;   /* it was made from its holder's, and differs in diff and what the */
    Pieces diff;  /* … holder wrote since it got it (late), and in all places from had on, which the
                   * holder filled later than it was made; else its holder was made from
                   * it, and they differ in what the holder wrote since */
    size_t had;
} Spare;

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
    size_t first;          /* so many places, the gap's too, it was copied with from the parent's */
    int depth;
    const Table *tail;     /* the only table that sees the last rows, if known */
    size_t tail_from;      /* … from this position on */
    Pieces since, late;    /* written since it was copied from the parent's, since a later spare came
                            * (both by the writing thread only) */
    Spare spare;
    struct RowBuf *child;  /* the last one copied from it, */
    bool moved;            /* … not to the same places: no use for each other's arrays */
} RowBuf;

enum { MAX_DEPTH = 4096 };

/* users, holders and the chain (tables are freed by any thread). */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

/* ---- pieces ---- */

static void piece_add(Pieces *x, uint32_t p) {
    int i = x->wild ? 1 : x->n;
    while (i > 0 && !x->wild && x->at[i - 1] != p) i--;
    if (i) return;
    if (x->n == MOST_PIECES) x->wild = true;
    else x->at[x->n++] = p;
}

static void pieces_join(Pieces *x, const Pieces *y) {
    x->wild |= y->wild;
    for (int i = 0; i < y->n && !x->wild; i++) piece_add(x, y->at[i]);
}

/* Rows lo … hi − 1 of t's array (its own, or behind what others see) are
 * written to. */
static void written(Table *t, size_t lo, size_t hi) {
    RowBuf *b = t->rb;
    if (!b || (b->since.wild && b->late.wild) || lo >= hi) return;
    const size_t p0 = (b->gap + lo) / PIECE, p1 = (b->gap + hi - 1) / PIECE;
    if (p1 - p0 >= MOST_PIECES) {
        b->since.wild = b->late.wild = true;
        return;
    }
    for (size_t p = p0; p <= p1; p++) {
        piece_add(&b->since, (uint32_t)p);
        piece_add(&b->late, (uint32_t)p);
    }
}

/* ---- buffers ---- */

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
    mem_free(b->spare.mem);
    free(b);
}

/* b's array has no users any more: the version made from it gets it, or
 * the one it was made from (after a rollback). False: neither wants it.
 * (mu held.) */
static bool give(RowBuf *b) {
    RowBuf *c = b->child, *p = b->parent;
    if (b->used < SPARE_ROWS || !b->items) return false;
    Spare s = {.mem = b->items - b->gap, .room = b->gap + b->cap};
    if (c && c->users && !c->moved && !c->spare.mem && p) {
        c->spare = s; /* (what is written in c since says where they differ) */
    } else if (p && p->users && !b->moved && !p->spare.mem) {
        s.later = true;
        s.diff = b->since;
        s.had = b->first;
        p->spare = s;
        p->late = (Pieces){0};
    } else {
        return false;
    }
    b->items = NULL;
    return true;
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
    Row **spare = NULL;
    if (!b->users) {
        spare = b->spare.mem;
        b->spare.mem = NULL;
        if (!give(b) && b->holders && b->parent) { /* only its own rows are still needed */
            items = b->items;
            b->items = NULL;
        }
    }
    while (b && !b->holders) {
        RowBuf *p = b->parent;
        vec_push(&dead, b);
        if (p) p->holders--;
        if (p && p->child == b) p->child = NULL;
        b = p;
    }
    pthread_mutex_unlock(&mu);
    items_free(items, gap);
    mem_free(spare);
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

/* A spare array made equal to b's first n rows; NULL: none is there. Those
 * of the versions before are looked at, too, as a reader may still use b's
 * parent. */
static Row **take_spare(const RowBuf *b, size_t n, size_t *room) {
    Pieces diff = {0}; /* where x's array differs from b's */
    Spare s = {0};
    pthread_mutex_lock(&mu);
    const RowBuf *x = b;
    for (int up = 0; up < 4 && x; up++) {
        if (x->spare.mem && x->spare.room > b->gap + n) {
            s = x->spare;
            ((RowBuf *)x)->spare.mem = NULL;
            pieces_join(&diff, s.later ? &s.diff : &x->since);
            if (s.later) pieces_join(&diff, &x->late);
            break;
        }
        pieces_join(&diff, &x->since);
        x = x->moved ? NULL : x->parent;
    }
    pthread_mutex_unlock(&mu);
    if (!s.mem) return NULL;
    Row *const *from = b->items - b->gap;
    const size_t end = b->gap + n;
    if (diff.wild) memcpy(s.mem + b->gap, b->items, sizeof(Row *) * n);
    for (int i = 0; i < diff.n && !diff.wild; i++) {
        const size_t lo = (size_t)diff.at[i] * PIECE;
        if (lo < end) memcpy(s.mem + lo, from + lo, sizeof(Row *) * (end - lo < PIECE ? end - lo : PIECE));
    }
    if (s.later && s.had < end && !diff.wild) memcpy(s.mem + s.had, from + s.had, sizeof(Row *) * (end - s.had));
#ifdef __SANITIZE_ADDRESS__
    if (n && memcmp(s.mem + b->gap, b->items, sizeof(Row *) * n) != 0) {
        fprintf(stderr, "rows: a spare array of %zu rows is not equal to the version's\n", n);
        abort();
    }
#endif
    *room = s.room;
    return s.mem;
}

/* An array of t's own with room for cap rows. */
static void rows_fork(Table *t, size_t cap) {
    RowBuf *b = t->rb;
    const size_t n = t->rows.len;
    if (cap < n) cap = n;
    const bool flat = b->depth >= MAX_DEPTH || b->chain_own > n / 2 + 1024;
    /* (a large gap is not worth its copy) */
    size_t gap = !flat && n >= SPARE_ROWS && t->rows_gap < n / 4 ? t->rows_gap : 0, room;
    Row **mem = !flat && gap == t->rows_gap && n >= SPARE_ROWS ? take_spare(b, n, &room) : NULL;
    if (!mem) {
        room = gap + cap;
        mem = mem_alloc(sizeof(Row *) * (room + 1));
        if (n) memcpy(mem + gap, t->rows.items, sizeof(Row *) * n);
    }
    const bool moved = gap != t->rows_gap;
    t->rows.items = mem + gap;
    t->rows.cap = room - gap;
    t->rows_gap = gap;
    if (flat) {
        for (size_t i = 0; i < n; i++) {
            if (i + 16 < n) __builtin_prefetch(t->rows.items[i + 16], 1);
            row_ref(t->rows.items[i]);
        }
        buf_release(b, t);
        t->rb = NULL;
        return;
    }
    RowBuf *f = buf_new(t->rows.items, n, t->rows.cap, gap);
    f->parent = b;
    f->depth = b->depth + 1;
    f->chain_own = b->chain_own;
    f->moved = moved;
    f->first = gap + n;
    pthread_mutex_lock(&mu);
    b->holders++;
    b->child = f;
    if (b->tail == t) b->tail = NULL; /* (its last rows stay: f has them) */
    pthread_mutex_unlock(&mu);
    buf_release(b, t);
    t->rb = f;
}

/* Is the array t's alone? */
static bool exclusive(const RowBuf *b) {
    pthread_mutex_lock(&mu);
    bool only = b->users == 1 && b->holders == 1;
    pthread_mutex_unlock(&mu);
    return only;
}

void rows_writable(Table *t) {
    rows_own(t);
    if (t->rb) t->rb->since.wild = t->rb->late.wild = true;
}

void rows_set(Table *t, size_t i, Row *r) {
    t->rows.items[i] = r;
    written(t, i, i + 1);
}

void rows_own(Table *t) {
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
    mem_free(b->spare.mem);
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
        if (t->rb) t->rb->since.wild = t->rb->late.wild = true;
    }
    if (n > t->rows.cap) big_vec_reserve(&t->rows, n);
    items_moved(t);
}

void rows_remove(Table *t, const size_t *pos, size_t n) {
    if (!n) return;
    Row **a = t->rows.items;
    const size_t len = t->rows.len;
    if (pos[n - 1] < len - pos[0]) { /* those before them move up */
        written(t, n, pos[n - 1] + 1);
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
        written(t, to, len - n);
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
        rows_own(t); /* (a fork, or the array alone) */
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
    written(t, b->used, b->used + 1);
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
