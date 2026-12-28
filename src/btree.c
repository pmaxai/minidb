#include "btree.h"

#include "util.h"

#include <stdlib.h>
#include <string.h>

#define HDR PAGE_HDR
#define ENTRY 24 /* u32 child, u32 rows, i64 max rowid, u64 gen */
#define FANOUT ((PAGE_SIZE - HDR) / ENTRY)
#define CELL_HDR BT_CELL_HDR
#define LOCAL_MAX BT_LOCAL_MAX
#define MAX_DEPTH 32
#define LOW_FILL ((PAGE_SIZE - HDR) / 4) /* leaves below this join a neighbour */

static void put_i64(uint8_t *p, int64_t v) { pg_put_u64(p, (uint64_t)v); }
static int64_t get_i64(const uint8_t *p) { return (int64_t)pg_u64(p); }

/* A leaf cell: its bytes (in a page or malloc'd) and size. */
typedef struct Cell {
    int64_t rowid;
    const uint8_t *bytes;
    size_t size;
} Cell;

typedef struct Entry {
    PageNo child;
    uint32_t rows;
    int64_t max;
    uint64_t gen;
    uint32_t used; /* a leaf written now: bytes in use (else 0) */
} Entry;

typedef VEC(Entry) EntryVec;

/* What bt_apply and bt_free need everywhere. */
typedef struct Ctx {
    Pager *p;
    const BtShare *sh;
} Ctx;

static Entry read_entry(const uint8_t *node, size_t i) {
    const uint8_t *e = node + HDR + i * ENTRY;
    return (Entry){pg_u32(e), pg_u32(e + 4), get_i64(e + 8), pg_u64(e + 16), 0};
}

/* The entry of cnt that holds row *skip of the node, *skip then counted
 * from its first row (cnt: past the last). Reads only the row counts: a
 * lookup by position passes half a node per level. */
static size_t entry_of(const uint8_t *node, size_t cnt, uint64_t *skip) {
    const uint8_t *rows = node + HDR + 4;
    uint64_t left = *skip;
    size_t i = 0;
    for (; i < cnt; i++, rows += ENTRY) {
        const uint32_t r = pg_u32(rows);
        if (left < r) break;
        left -= r;
    }
    *skip = left;
    return i;
}

/* The entries of an interior node, 0 if its count is impossible. */
static size_t node_count(const uint8_t *node) {
    size_t n = pg_count(node);
    return n <= FANOUT ? n : 0;
}

/* The cell at off; false when it does not fit the page. */
static bool read_cell(const uint8_t *leaf, size_t off, Cell *c) {
    if (off + CELL_HDR > PAGE_SIZE) return false;
    const uint8_t *b = leaf + off;
    uint32_t total = pg_u32(b + 8), local = pg_u16(b + 12);
    c->rowid = get_i64(b);
    c->bytes = b;
    c->size = CELL_HDR + local + (total > local ? 4 : 0);
    return local <= total && off + c->size <= PAGE_SIZE;
}

/* The chain page of a cell whose value is not in the leaf, else 0. */
static PageNo cell_chain(const uint8_t *b) {
    uint32_t total = pg_u32(b + 8), local = pg_u16(b + 12);
    return total > local ? pg_u32(b + CELL_HDR + local) : 0;
}

static bool is_shared(const Ctx *x, PageNo n, bool chain, int64_t key, uint64_t gen) {
    return x->sh && x->sh->shared && gen != pager_next_gen(x->p) && x->sh->shared(x->sh->ud, n, chain, key, gen);
}

static bool free_chain(const Ctx *x, PageNo first, int64_t key) {
    const uint8_t *c = pager_new_page(x->p, first);
    if (!c) return false;
    return is_shared(x, first, true, key, pg_gen(c)) || pager_free_chain(x->p, first);
}

void bt_cell_header(uint8_t *cell, int64_t rowid, uint32_t len) {
    put_i64(cell, rowid);
    pg_put_u32(cell + 8, len);
    pg_put_u16(cell + 12, (uint16_t)len);
}

/* Builds the cell for a new value (its chain is written now). */
static uint8_t *make_cell(Pager *p, const BtChange *c, size_t *size) {
    bool chain = c->len > LOCAL_MAX;
    uint16_t local = chain ? 0 : (uint16_t)c->len;
    *size = CELL_HDR + local + (chain ? 4 : 0);
    uint8_t *cell = xmalloc(*size);
    put_i64(cell, c->rowid);
    pg_put_u32(cell + 8, c->len);
    pg_put_u16(cell + 12, local);
    if (!chain) {
        if (local) memcpy(cell + CELL_HDR, c->data, local);
        return cell;
    }
    PageNo first = pager_write_chain(p, c->data, c->len);
    if (!first) {
        free(cell);
        return NULL;
    }
    pg_put_u32(cell + CELL_HDR, first);
    return cell;
}

/* Writes cells into leaves: full ones when rows were appended at the
 * tree's end (append), else evenly filled ones, so that later inserts
 * between them find room. */
static bool pack_leaves(Pager *p, const Cell *cells, size_t n, bool append, EntryVec *out) {
    uint8_t buf[PAGE_SIZE];
    size_t left = 0;
    for (size_t i = 0; i < n; i++) left += cells[i].size;
    const size_t room = PAGE_SIZE - HDR;
    for (size_t i = 0; i < n;) {
        size_t leaves = (left + room - 1) / room, goal = append || leaves < 2 ? room : left / leaves + 1;
        size_t used = 0, k = 0, first = i;
        while (i < n && used + cells[i].size <= room && (used < goal || k == 0)) {
            if (k == 0) pg_init(buf, PG_LEAF, 0, 0, pager_next_gen(p));
            memcpy(buf + HDR + used, cells[i].bytes, cells[i].size);
            used += cells[i].size;
            i++, k++;
        }
        left -= used;
        pg_put_u16(buf + 2, (uint16_t)(i - first));
        PageNo pg = pager_alloc(p);
        if (!pager_write(p, pg, buf)) return false;
        vec_push(out, ((Entry){pg, (uint32_t)(i - first), cells[i - 1].rowid, pager_next_gen(p), (uint32_t)used}));
    }
    return true;
}

/* Interior nodes over entries, split evenly. */
static bool pack_interior(Pager *p, const Entry *e, size_t n, EntryVec *out) {
    size_t nodes = (n + FANOUT - 1) / FANOUT, i = 0;
    uint8_t buf[PAGE_SIZE];
    for (size_t k = 0; k < nodes; k++) {
        size_t take = (n - i) / (nodes - k);
        uint32_t rows = 0;
        pg_init(buf, PG_INTERIOR, (uint32_t)take, 0, pager_next_gen(p));
        for (size_t j = 0; j < take; j++) {
            uint8_t *b = buf + HDR + j * ENTRY;
            const Entry *x = &e[i + j];
            pg_put_u32(b, x->child);
            pg_put_u32(b + 4, x->rows);
            put_i64(b + 8, x->max);
            pg_put_u64(b + 16, x->gen);
            rows += x->rows;
        }
        PageNo pg = pager_alloc(p);
        if (!pager_write(p, pg, buf)) return false;
        vec_push(out, ((Entry){pg, rows, e[i + take - 1].max, pager_next_gen(p), 0}));
        i += take;
    }
    return true;
}

/* Merges the leaf's cells (leaf may be NULL: empty) with the changes. */
static bool apply_leaf(const Ctx *x, const uint8_t *leaf, const BtChange *ch, size_t n, EntryVec *out) {
    VEC(Cell) cells = {0};
    VEC(uint8_t *) owned = {0};
    size_t ncells = leaf ? pg_count(leaf) : 0, off = HDR, j = 0;
    bool ok = true;
    int64_t last_old = INT64_MIN;
    for (size_t i = 0; ok && (i < ncells || j < n);) {
        Cell old = {0};
        if (i < ncells && !read_cell(leaf, off, &old)) {
            ok = false;
            break;
        }
        if (i < ncells) last_old = old.rowid;
        if (i < ncells && (j >= n || old.rowid < ch[j].rowid)) {
            vec_push(&cells, old);
            off += old.size, i++;
            continue;
        }
        if (i < ncells && old.rowid == ch[j].rowid) {
            PageNo chain = cell_chain(old.bytes);
            if (chain) ok = free_chain(x, chain, old.rowid);
            off += old.size, i++;
        }
        if (!ch[j].del && ch[j].cell) { /* (made by the caller: row_write cells) */
            vec_push(&cells, ((Cell){.rowid = ch[j].rowid, .bytes = ch[j].data, .size = ch[j].len}));
        } else if (!ch[j].del) {
            Cell c = {.rowid = ch[j].rowid};
            uint8_t *bytes = make_cell(x->p, &ch[j], &c.size);
            if (!bytes) {
                ok = false;
                break;
            }
            c.bytes = bytes;
            vec_push(&owned, bytes);
            vec_push(&cells, c);
        }
        j++;
    }
    if (ok) {
        bool append = !ncells || (n && !ch[n - 1].del && ch[0].rowid > last_old);
        ok = pack_leaves(x->p, cells.items, cells.len, append, out);
    }
    for (size_t i = 0; i < owned.len; i++) free(owned.items[i]);
    vec_free(&owned);
    vec_free(&cells);
    return ok;
}

static size_t leaf_used(const uint8_t *leaf) {
    size_t off = HDR;
    Cell c;
    for (uint32_t i = 0; i < pg_count(leaf); i++) {
        if (!read_cell(leaf, off, &c)) return PAGE_SIZE;
        off += c.size;
    }
    return off - HDR;
}

/* Joins entry i (a leaf written now) with entry i + 1, if both fit one
 * page; *done tells. */
static bool join_leaves(const Ctx *x, EntryVec *kids, size_t i, bool *done) {
    Entry *a = &kids->items[i], *b = &kids->items[i + 1];
    const uint8_t *pa = pager_new_page(x->p, a->child), *pb = pager_new_page(x->p, b->child);
    *done = false;
    if (!pa || !pb || pg_type(pa) != PG_LEAF || pg_type(pb) != PG_LEAF) return false;
    size_t ua = leaf_used(pa), ub = leaf_used(pb);
    if (ua + ub > PAGE_SIZE - HDR) return true;
    uint8_t buf[PAGE_SIZE];
    pg_init(buf, PG_LEAF, pg_count(pa) + pg_count(pb), 0, pager_next_gen(x->p));
    memcpy(buf + HDR, pa + HDR, ua);
    memcpy(buf + HDR + ua, pb + HDR, ub);
    for (int k = 0; k < 2; k++) {
        const Entry *e = k ? b : a;
        const uint8_t *pg = k ? pb : pa;
        int64_t key = get_i64(pg + HDR);
        uint64_t gen = pg_gen(pg);
        if (!is_shared(x, e->child, false, key, gen)) pager_free(x->p, e->child, gen);
    }
    PageNo n = pager_alloc(x->p);
    if (!pager_write(x->p, n, buf)) return false;
    *a = (Entry){n, a->rows + b->rows, b->max, pager_next_gen(x->p), (uint32_t)(ua + ub)};
    memmove(b, b + 1, sizeof(Entry) * (kids->len - i - 2));
    kids->len--;
    *done = true;
    return true;
}

static bool join_small(const Ctx *x, EntryVec *kids) {
    for (size_t i = 0; i < kids->len; i++) {
        if (!kids->items[i].used || kids->items[i].used >= LOW_FILL || kids->len < 2) continue;
        bool done = false;
        if (i + 1 < kids->len && !join_leaves(x, kids, i, &done)) return false;
        if (!done && i > 0 && !join_leaves(x, kids, i - 1, &done)) return false;
    }
    return true;
}

static bool apply_node(const Ctx *x, PageNo pg, const BtChange *ch, size_t n, EntryVec *out, int depth) {
    if (depth > MAX_DEPTH) return false;
    const uint8_t *page = pager_new_page(x->p, pg);
    if (!page || (pg_type(page) != PG_LEAF && pg_type(page) != PG_INTERIOR) || pg_count(page) == 0) return false;
    /* (a copy: a page written in this commit lives in a buffer that may be
     * written out and used again) */
    uint8_t buf[PAGE_SIZE];
    memcpy(buf, page, PAGE_SIZE);
    bool leaf = pg_type(buf) == PG_LEAF;
    int64_t key = get_i64(buf + HDR + (leaf ? 0 : 8)); /* a rowid the subtree covers */
    if (!is_shared(x, pg, false, key, pg_gen(buf))) pager_free(x->p, pg, pg_gen(buf));
    if (leaf) return apply_leaf(x, buf, ch, n, out);
    size_t cnt = node_count(buf), j = 0;
    EntryVec kids = {0};
    bool ok = cnt > 0;
    for (size_t i = 0; ok && i < cnt; i++) {
        Entry e = read_entry(buf, i);
        size_t k = j;
        if (i + 1 == cnt) k = n;
        else while (k < n && ch[k].rowid <= e.max) k++;
        if (k == j) vec_push(&kids, e); /* untouched child keeps its page */
        else ok = apply_node(x, e.child, ch + j, k - j, &kids, depth + 1);
        j = k;
    }
    if (ok) ok = join_small(x, &kids);
    if (ok && kids.len) ok = pack_interior(x->p, kids.items, kids.len, out);
    vec_free(&kids);
    return ok;
}

/* The root *e, a page of an earlier commit: a tree that lost the rest of its
 * pages. Written anew: readers with rows in memory know by the generation of
 * the root that there are changes. */
static bool renew_root(const Ctx *x, Entry *e) {
    const uint8_t *page = pager_new_page(x->p, e->child);
    if (!page) return false;
    uint8_t buf[PAGE_SIZE];
    memcpy(buf, page, PAGE_SIZE);
    const bool leaf = pg_type(buf) == PG_LEAF;
    pg_put_u64(buf + 8, pager_next_gen(x->p)); /* (pg_gen) */
    if (!is_shared(x, e->child, false, get_i64(buf + HDR + (leaf ? 0 : 8)), e->gen)) pager_free(x->p, e->child, e->gen);
    e->child = pager_alloc(x->p);
    e->gen = pager_next_gen(x->p);
    return pager_write(x->p, e->child, buf);
}

bool bt_apply(Pager *p, const BtTree *t, const BtChange *ch, size_t n, const BtShare *sh, BtTree *out) {
    *out = *t;
    if (n == 0) return true;
    Ctx x = {p, sh};
    EntryVec level = {0};
    bool ok = t->root ? apply_node(&x, t->root, ch, n, &level, 0) : apply_leaf(&x, NULL, ch, n, &level);
    while (ok && level.len > 1) {
        EntryVec up = {0};
        ok = pack_interior(p, level.items, level.len, &up);
        vec_free(&level);
        level = up;
    }
    *out = (BtTree){0, pager_next_gen(p), 0};
    if (ok && level.len) {
        Entry e = level.items[0];
        /* an interior root with one child is not needed */
        for (;;) {
            const uint8_t *b = pager_new_page(p, e.child);
            if (!b || pg_type(b) != PG_INTERIOR || pg_count(b) != 1) break;
            Entry c = read_entry(b, 0);
            pager_free(p, e.child, pg_gen(b));
            e = c;
        }
        if (e.gen != pager_next_gen(p)) ok = renew_root(&x, &e);
        *out = (BtTree){e.child, e.gen, e.rows};
    }
    vec_free(&level);
    return ok;
}

/* Calls fn with the cell's whole value. */
static bool visit_cell(Pager *p, const uint8_t *c, BtVisit fn, void *ud) {
    uint32_t total = pg_u32(c + 8), local = pg_u16(c + 12);
    if (total == local) return fn(ud, get_i64(c), c + CELL_HDR, total);
    uint8_t *data = xmalloc((size_t)total + 1);
    memcpy(data, c + CELL_HDR, local);
    bool ok = pager_read_chain(p, cell_chain(c), data + local, total - local) && fn(ud, get_i64(c), data, total);
    free(data);
    return ok;
}

/* The child of an interior node that covers rowid (count = none). */
static size_t child_for(const uint8_t *node, size_t count, int64_t rowid) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (get_i64(node + HDR + mid * ENTRY + 8) < rowid) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Rows are read in rowid order, and an interior page says the largest
 * rowid of every child: a page of another place (a damaged file) shows by
 * its rowids. What walks the tree keeps the last one. */
typedef struct Order {
    int64_t last;
    bool any;
} Order;

static inline bool in_order(Order *o, int64_t rowid, int64_t max) {
    if ((o->any && rowid <= o->last) || rowid > max) return false;
    o->last = rowid;
    o->any = true;
    return true;
}

/* The leaf cell of rowid; false when the leaf has none (*bad: damaged; a
 * leaf below an interior page has a rowid that large). */
static bool find_cell(const uint8_t *leaf, int64_t rowid, bool below, Cell *c, bool *bad) {
    size_t off = HDR;
    *bad = false;
    for (uint32_t i = 0; i < pg_count(leaf); i++) {
        if (!read_cell(leaf, off, c)) {
            *bad = true;
            return false;
        }
        if (c->rowid >= rowid) return c->rowid == rowid;
        off += c->size;
    }
    *bad = below;
    return false;
}

bool bt_get(Pager *p, PageNo root, int64_t rowid, BtVisit fn, void *ud) { return bt_get_old(p, root, rowid, UINT64_MAX, fn, ud); }

bool bt_get_old(Pager *p, PageNo root, int64_t rowid, uint64_t since, BtVisit fn, void *ud) {
    PageNo pg = root;
    for (int depth = 0; pg && depth <= MAX_DEPTH; depth++) {
        const uint8_t *b = pager_page(p, pg);
        if (!b) return false;
        if (pg_type(b) == PG_INTERIOR) {
            size_t cnt = node_count(b), i = child_for(b, cnt, rowid);
            if (!cnt) return false;
            if (i == cnt) return true; /* above every rowid */
            pg = read_entry(b, i).child;
            continue;
        }
        if (pg_type(b) != PG_LEAF) return false;
        if (pg_gen(b) > since) return true;
        Cell c;
        bool bad;
        if (find_cell(b, rowid, depth > 0, &c, &bad)) return visit_cell(p, c.bytes, fn, ud);
        return !bad;
    }
    return pg == 0;
}

typedef struct GetEach {
    BtVisit fn;
    void *ud;
} GetEach;

/* The rows ids[0 … n) (ascending) below page pg, whose largest rowid is max. */
static bool each_of(Pager *p, PageNo pg, const int64_t *ids, size_t n, int64_t max, int depth, const GetEach *g) {
    const uint8_t *b = depth <= MAX_DEPTH ? pager_page(p, pg) : NULL;
    if (!b) return false;
    if (pg_type(b) == PG_INTERIOR) {
        const size_t cnt = node_count(b);
        size_t i = child_for(b, cnt, ids[0]);
        for (; i < cnt && n; i++) {
            const Entry e = read_entry(b, i);
            size_t m = 0, hi = n;
            while (m < hi) { /* those up to e.max */
                const size_t mid = (m + hi) / 2;
                if (ids[mid] <= e.max) m = mid + 1;
                else hi = mid;
            }
            if (e.max > max || (m && !each_of(p, e.child, ids, m, e.max, depth + 1, g))) return false;
            ids += m;
            n -= m;
        }
        return cnt > 0; /* (the others are above every rowid) */
    }
    if (pg_type(b) != PG_LEAF) return false;
    Order order = {0};
    size_t off = HDR;
    for (uint32_t i = 0; i < pg_count(b) && n; i++) {
        Cell c;
        if (!read_cell(b, off, &c) || !in_order(&order, c.rowid, max)) return false;
        off += c.size;
        while (n && ids[0] < c.rowid) ids++, n--; /* (no such row) */
        if (!n || ids[0] != c.rowid) continue;
        if (!visit_cell(p, c.bytes, g->fn, g->ud)) return false;
        ids++, n--;
    }
    return !n || !depth; /* (a leaf below others has a row as large as max) */
}

bool bt_get_each(Pager *p, PageNo root, const int64_t *ids, size_t n, BtVisit fn, void *ud) {
    return !root || !n || each_of(p, root, ids, n, INT64_MAX, 0, &(GetEach){fn, ud});
}

bool bt_rank(Pager *p, PageNo root, int64_t rowid, bool upto, uint64_t *n) {
    *n = 0;
    PageNo pg = root;
    for (int depth = 0; pg && depth <= MAX_DEPTH; depth++) {
        const uint8_t *b = pager_page(p, pg);
        if (!b) return false;
        if (pg_type(b) == PG_INTERIOR) {
            size_t cnt = node_count(b), at = child_for(b, cnt, rowid);
            if (!cnt) return false;
            for (size_t i = 0; i < at; i++) *n += read_entry(b, i).rows;
            if (at == cnt) return true;
            pg = read_entry(b, at).child;
            continue;
        }
        if (pg_type(b) != PG_LEAF) return false;
        size_t off = HDR;
        for (uint32_t i = 0; i < pg_count(b); i++) {
            Cell c;
            if (!read_cell(b, off, &c)) return false;
            if (c.rowid > rowid || (c.rowid == rowid && !upto)) return true;
            ++*n;
            off += c.size;
        }
        return true;
    }
    return pg == 0;
}

typedef struct Slice {
    uint64_t skip, left;
    Order order;
    BtVisit fn;
    void *ud;
} Slice;

static bool slice_node(Pager *p, PageNo pg, Slice *s, int64_t max, int depth) {
    const uint8_t *b = depth <= MAX_DEPTH ? pager_page(p, pg) : NULL;
    if (!b) return false;
    if (pg_type(b) == PG_INTERIOR) {
        size_t cnt = node_count(b);
        size_t i = entry_of(b, cnt, &s->skip);
        if (i && i < cnt) s->order = (Order){read_entry(b, i - 1).max, true};
        for (; i < cnt && s->left; i++) {
            const Entry e = read_entry(b, i);
            if (e.max > max || !slice_node(p, e.child, s, e.max, depth + 1)) return false;
            if (s->left && s->order.last != e.max) return false;
        }
        return cnt > 0;
    }
    if (pg_type(b) != PG_LEAF) return false;
    size_t off = HDR;
    for (uint32_t i = 0; i < pg_count(b) && s->left; i++) {
        Cell c;
        if (!read_cell(b, off, &c) || !in_order(&s->order, c.rowid, max)) return false;
        off += c.size;
        if (s->skip) {
            s->skip--;
            continue;
        }
        if (!visit_cell(p, c.bytes, s->fn, s->ud)) return false;
        s->left--;
    }
    return true;
}

bool bt_slice(Pager *p, PageNo root, uint64_t from, uint64_t n, BtVisit fn, void *ud) {
    Slice s = {.skip = from, .left = n, .fn = fn, .ud = ud};
    return !root || !n || (slice_node(p, root, &s, INT64_MAX, 0) && !s.left);
}

bool bt_in_page(uint32_t len) { return len <= LOCAL_MAX; }

bool bt_row_bytes(Pager *p, PageNo root, uint64_t *bytes) {
    PageNo pg = root;
    for (int depth = 0; pg && depth <= MAX_DEPTH; depth++) {
        const uint8_t *b = pager_page(p, pg);
        if (!b) return false;
        if (pg_type(b) == PG_INTERIOR) {
            if (!node_count(b)) return false;
            pg = read_entry(b, 0).child;
            continue;
        }
        size_t off = HDR;
        uint64_t sum = 0;
        for (uint32_t i = 0; i < pg_count(b); i++) {
            Cell c;
            if (!read_cell(b, off, &c)) return false;
            sum += pg_u32(c.bytes + 8);
            off += c.size;
        }
        *bytes = pg_count(b) ? sum / pg_count(b) : 0;
        return true;
    }
    return false;
}

static bool delta_node(Pager *p, PageNo pg, uint64_t since, const BtDelta *cb, Order *o, int64_t max, int depth) {
    const uint8_t *b = depth <= MAX_DEPTH ? pager_page(p, pg) : NULL;
    if (!b) return false;
    if (pg_type(b) == PG_INTERIOR) {
        size_t cnt = node_count(b);
        for (size_t i = 0; i < cnt; i++) {
            Entry e = read_entry(b, i);
            bool same = e.gen <= since || (cb->same && cb->same(cb->same_ud, e.child, e.max));
            if (same && !in_order(o, e.max, max)) return false;
            if (!(same ? cb->keep(cb->ud, e.rows, e.max) : e.max <= max && delta_node(p, e.child, since, cb, o, e.max, depth + 1))) return false;
            if (o->last != e.max) return false;
        }
        return cnt > 0;
    }
    if (pg_type(b) != PG_LEAF) return false;
    size_t off = HDR;
    for (uint32_t i = 0; i < pg_count(b); i++) {
        Cell c;
        if (!read_cell(b, off, &c) || !in_order(o, c.rowid, max) || !visit_cell(p, c.bytes, cb->row, cb->ud)) return false;
        off += c.size;
    }
    return true;
}

bool bt_delta(Pager *p, const BtTree *t, uint64_t since, const BtDelta *cb) {
    if (!t->root) return true;
    Order o = {0};
    return delta_node(p, t->root, since, cb, &o, INT64_MAX, 0);
}

static bool keep_none(void *ud, uint64_t rows, int64_t max) {
    (void)ud, (void)rows, (void)max;
    return false; /* (no generation is ≤ 0) */
}

bool bt_scan(Pager *p, PageNo root, BtVisit fn, void *ud) {
    BtDelta cb = {.row = fn, .keep = keep_none, .ud = ud};
    Order o = {0};
    return root == 0 || delta_node(p, root, 0, &cb, &o, INT64_MAX, 0);
}

static bool free_node(const Ctx *x, PageNo pg, int depth) {
    const uint8_t *b = depth <= MAX_DEPTH ? pager_new_page(x->p, pg) : NULL;
    if (!b || (pg_type(b) != PG_LEAF && pg_type(b) != PG_INTERIOR) || pg_count(b) == 0) return false;
    uint8_t buf[PAGE_SIZE];
    memcpy(buf, b, PAGE_SIZE);
    bool leaf = pg_type(buf) == PG_LEAF;
    if (is_shared(x, pg, false, get_i64(buf + HDR + (leaf ? 0 : 8)), pg_gen(buf))) return true; /* and all below it */
    pager_free(x->p, pg, pg_gen(buf));
    if (!leaf) {
        for (size_t i = 0; i < node_count(buf); i++) {
            if (!free_node(x, read_entry(buf, i).child, depth + 1)) return false;
        }
        return true;
    }
    size_t off = HDR;
    for (uint32_t i = 0; i < pg_count(buf); i++) {
        Cell c;
        if (!read_cell(buf, off, &c)) return false;
        PageNo chain = cell_chain(c.bytes);
        if (chain && !free_chain(x, chain, c.rowid)) return false;
        off += c.size;
    }
    return true;
}

bool bt_free(Pager *p, PageNo root, const BtShare *sh) {
    Ctx x = {p, sh};
    return root == 0 || free_node(&x, root, 0);
}

bool bt_holds(Pager *p, PageNo root, PageNo page, bool chain, int64_t key, bool running) {
    PageNo pg = root;
    for (int depth = 0; pg && depth <= MAX_DEPTH; depth++) {
        if (pg == page && !chain) return true;
        const uint8_t *b = running ? pager_new_page(p, pg) : pager_page(p, pg);
        if (!b) return true; /* (damaged: free nothing) */
        if (pg_type(b) == PG_INTERIOR) {
            size_t cnt = node_count(b), i = child_for(b, cnt, key);
            if (i == cnt) return false;
            pg = read_entry(b, i).child;
            continue;
        }
        Cell c;
        bool bad;
        if (!chain) return false;
        return find_cell(b, key, depth > 0, &c, &bad) ? cell_chain(c.bytes) == page : bad;
    }
    return false;
}

/* ---- integrity check ---- */

typedef struct Check {
    Pager *p;
    uint64_t max_gen;
    bool (*page)(void *ud, PageNo n);
    void *ud;
    const char *bad;
} Check;

static bool wrong(Check *k, const char *what) {
    k->bad = what;
    return false;
}

static bool check_chain(Check *k, PageNo n, uint32_t len, uint64_t gen) {
    while (len) {
        const uint8_t *c = pager_page(k->p, n);
        if (!c || pg_type(c) != PG_CHAIN || pg_gen(c) > gen) return wrong(k, "a row's overflow page is damaged");
        k->page(k->ud, n);
        len -= len < CHAIN_DATA ? len : CHAIN_DATA;
        n = pg_aux(c);
    }
    return n == 0 || wrong(k, "a row's overflow chain is too long");
}

/* The subtree at n holds rowids in (lo, hi]; *rows counts them, *last is
 * the largest. */
static bool check_node(Check *k, PageNo n, uint64_t gen, int64_t lo, bool has_lo, uint64_t *rows, int64_t *last, int depth) {
    const uint8_t *b = depth <= MAX_DEPTH ? pager_page(k->p, n) : NULL;
    if (!b) return wrong(k, "a page number is out of range");
    if (pg_gen(b) != gen || gen > k->max_gen) return wrong(k, "a page is not the one its parent names");
    bool seen = !k->page(k->ud, n);
    if (pg_type(b) == PG_INTERIOR) {
        size_t cnt = node_count(b);
        if (!cnt) return wrong(k, "an interior page is empty");
        for (size_t i = 0; i < cnt; i++) {
            Entry e = read_entry(b, i);
            if (has_lo && e.max <= lo) return wrong(k, "interior entries are out of order");
            if (!seen) {
                uint64_t r = 0;
                int64_t m = 0;
                if (e.gen > gen) return wrong(k, "a page is newer than its parent");
                if (!check_node(k, e.child, e.gen, lo, has_lo, &r, &m, depth + 1)) return false;
                if (r != e.rows) return wrong(k, "a row count is wrong");
                if (m != e.max) return wrong(k, "a largest rowid is wrong");
            }
            *rows += e.rows;
            lo = e.max, has_lo = true;
        }
        *last = lo;
        return true;
    }
    if (pg_type(b) != PG_LEAF) return wrong(k, "a page has the wrong type");
    if (!pg_count(b)) return wrong(k, "a leaf page is empty");
    size_t off = HDR;
    for (uint32_t i = 0; i < pg_count(b); i++) {
        Cell c;
        if (!read_cell(b, off, &c)) return wrong(k, "a row does not fit its page");
        if (has_lo && c.rowid <= lo) return wrong(k, "rows are out of order");
        lo = c.rowid, has_lo = true;
        uint32_t total = pg_u32(c.bytes + 8), local = pg_u16(c.bytes + 12);
        if (!seen && total > local && !check_chain(k, cell_chain(c.bytes), total - local, gen)) return false;
        off += c.size;
    }
    *rows += pg_count(b);
    *last = lo;
    return true;
}

const char *bt_check(Pager *p, const BtTree *t, uint64_t max_gen, bool (*page)(void *ud, PageNo n), void *ud) {
    Check k = {p, max_gen, page, ud, NULL};
    uint64_t rows = 0;
    int64_t last = 0;
    if (t->root && check_node(&k, t->root, t->gen, 0, false, &rows, &last, 0) && rows != t->rows) {
        k.bad = "the table's row count is wrong";
    }
    return k.bad;
}
