#include "btree.h"

#include "util.h"

#include <stdlib.h>
#include <string.h>

#define HDR 8
#define LEAF 1
#define INTERIOR 2
#define ENTRY 12                          /* u32 child + i64 max rowid */
#define FANOUT ((PAGE_SIZE - HDR) / ENTRY)
#define CELL_HDR 14
#define LOCAL_MAX (PAGE_SIZE - HDR - CELL_HDR) /* larger values overflow */
#define OVF_DATA (PAGE_SIZE - 4)
#define MAX_DEPTH 32

static void put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void put_i64(uint8_t *p, int64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((uint64_t)v >> (8 * i));
}
static uint16_t get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get_u32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i);
    return v;
}
static int64_t get_i64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return (int64_t)v;
}

/* A leaf cell: its bytes (in a page buffer or malloc'd) and size. */
typedef struct Cell {
    int64_t rowid;
    const uint8_t *bytes;
    size_t size;
} Cell;

typedef struct Entry {
    PageNo child;
    int64_t max;
} Entry;

typedef VEC(Entry) EntryVec;

static size_t cell_size(const uint8_t *c) {
    uint32_t total = get_u32(c + 8);
    uint16_t local = get_u16(c + 12);
    return CELL_HDR + local + (total > local ? 4 : 0);
}

static bool free_overflow(Pager *p, PageNo n) {
    uint8_t buf[PAGE_SIZE];
    for (int guard = 0; n && guard < (1 << 22); guard++) {
        if (!pager_read(p, n, buf)) return false;
        pager_free(p, n);
        n = get_u32(buf);
    }
    return true;
}

/* Builds the cell for a new value (overflow pages written now). */
static uint8_t *make_cell(Pager *p, const BtChange *c, size_t *size) {
    bool ovf = c->len > LOCAL_MAX;
    uint16_t local = ovf ? 0 : (uint16_t)c->len;
    *size = CELL_HDR + local + (ovf ? 4 : 0);
    uint8_t *cell = xmalloc(*size);
    put_i64(cell, c->rowid);
    put_u32(cell + 8, c->len);
    put_u16(cell + 12, local);
    if (!ovf) {
        if (local) memcpy(cell + CELL_HDR, c->data, local);
        return cell;
    }
    /* chain written back to front so each page knows its successor */
    size_t npages = (c->len + OVF_DATA - 1) / OVF_DATA;
    PageNo next = 0;
    uint8_t buf[PAGE_SIZE];
    for (size_t i = npages; i-- > 0;) {
        size_t off = i * OVF_DATA, n = c->len - off < OVF_DATA ? c->len - off : OVF_DATA;
        memset(buf, 0, sizeof buf);
        put_u32(buf, next);
        memcpy(buf + 4, c->data + off, n);
        PageNo pg = pager_alloc(p);
        if (!pager_write(p, pg, buf)) {
            free(cell);
            return NULL;
        }
        next = pg;
    }
    put_u32(cell + CELL_HDR, next);
    return cell;
}

/* Writes cells into as many full leaves as needed. */
static bool pack_leaves(Pager *p, const Cell *cells, size_t n, EntryVec *out) {
    uint8_t buf[PAGE_SIZE];
    size_t i = 0;
    while (i < n) {
        memset(buf, 0, sizeof buf);
        buf[0] = LEAF;
        size_t used = HDR, k = 0;
        while (i < n && used + cells[i].size <= PAGE_SIZE) {
            memcpy(buf + used, cells[i].bytes, cells[i].size);
            used += cells[i].size;
            i++, k++;
        }
        put_u16(buf + 2, (uint16_t)k);
        PageNo pg = pager_alloc(p);
        if (!pager_write(p, pg, buf)) return false;
        vec_push(out, ((Entry){pg, cells[i - 1].rowid}));
    }
    return true;
}

/* Interior nodes over entries, split evenly. */
static bool pack_interior(Pager *p, const Entry *e, size_t n, EntryVec *out) {
    size_t nodes = (n + FANOUT - 1) / FANOUT, i = 0;
    uint8_t buf[PAGE_SIZE];
    for (size_t k = 0; k < nodes; k++) {
        size_t take = (n - i) / (nodes - k);
        memset(buf, 0, sizeof buf);
        buf[0] = INTERIOR;
        put_u16(buf + 2, (uint16_t)take);
        for (size_t j = 0; j < take; j++) {
            put_u32(buf + HDR + j * ENTRY, e[i + j].child);
            put_i64(buf + HDR + j * ENTRY + 4, e[i + j].max);
        }
        PageNo pg = pager_alloc(p);
        if (!pager_write(p, pg, buf)) return false;
        vec_push(out, ((Entry){pg, e[i + take - 1].max}));
        i += take;
    }
    return true;
}

/* Merges the leaf's cells (buf may be NULL: empty) with the changes. */
static bool apply_leaf(Pager *p, const uint8_t *buf, const BtChange *ch, size_t n, EntryVec *out) {
    VEC(Cell) cells = {0};
    VEC(uint8_t *) owned = {0};
    size_t ncells = buf ? get_u16(buf + 2) : 0, off = HDR, j = 0;
    bool ok = true;
    for (size_t i = 0; ok && (i < ncells || j < n);) {
        Cell old = {0};
        if (i < ncells) {
            old.bytes = buf + off;
            old.rowid = get_i64(old.bytes);
            old.size = cell_size(old.bytes);
            if (off + old.size > PAGE_SIZE) {
                ok = false;
                break;
            }
        }
        if (i < ncells && (j >= n || old.rowid < ch[j].rowid)) {
            vec_push(&cells, old);
            off += old.size, i++;
            continue;
        }
        if (i < ncells && old.rowid == ch[j].rowid) {
            uint32_t total = get_u32(old.bytes + 8);
            if (total > get_u16(old.bytes + 12)) ok = free_overflow(p, get_u32(old.bytes + CELL_HDR + get_u16(old.bytes + 12)));
            off += old.size, i++;
        }
        if (!ch[j].del) {
            Cell c = {.rowid = ch[j].rowid};
            uint8_t *bytes = make_cell(p, &ch[j], &c.size);
            if (!bytes) ok = false;
            c.bytes = bytes;
            vec_push(&owned, bytes);
            vec_push(&cells, c);
        }
        j++;
    }
    if (ok) ok = pack_leaves(p, cells.items, cells.len, out);
    for (size_t i = 0; i < owned.len; i++) free(owned.items[i]);
    vec_free(&owned);
    vec_free(&cells);
    return ok;
}

static bool apply_node(Pager *p, PageNo pg, const BtChange *ch, size_t n, EntryVec *out, int depth) {
    if (depth > MAX_DEPTH) return false;
    uint8_t buf[PAGE_SIZE];
    if (!pager_read(p, pg, buf)) return false;
    pager_free(p, pg);
    if (buf[0] == LEAF) return apply_leaf(p, buf, ch, n, out);
    if (buf[0] != INTERIOR) return false;
    size_t cnt = get_u16(buf + 2), j = 0;
    EntryVec kids = {0};
    bool ok = true;
    for (size_t i = 0; ok && i < cnt; i++) {
        Entry e = {get_u32(buf + HDR + i * ENTRY), get_i64(buf + HDR + i * ENTRY + 4)};
        size_t k = j;
        if (i + 1 == cnt) k = n;
        else while (k < n && ch[k].rowid <= e.max) k++;
        if (k == j) vec_push(&kids, e); /* untouched child keeps its page */
        else ok = apply_node(p, e.child, ch + j, k - j, &kids, depth + 1);
        j = k;
    }
    if (ok && kids.len) ok = pack_interior(p, kids.items, kids.len, out);
    vec_free(&kids);
    return ok;
}

bool bt_apply(Pager *p, PageNo root, const BtChange *ch, size_t n, PageNo *new_root) {
    if (n == 0) {
        *new_root = root;
        return true;
    }
    EntryVec level = {0};
    bool ok = root ? apply_node(p, root, ch, n, &level, 0) : apply_leaf(p, NULL, ch, n, &level);
    while (ok && level.len > 1) {
        EntryVec up = {0};
        ok = pack_interior(p, level.items, level.len, &up);
        vec_free(&level);
        level = up;
    }
    *new_root = ok && level.len ? level.items[0].child : 0;
    vec_free(&level);
    return ok;
}

/* Calls fn with the cell's whole value (overflow pages joined). */
static bool visit_cell(Pager *p, const uint8_t *c, bool mark, BtVisit fn, void *ud) {
    uint32_t total = get_u32(c + 8);
    uint16_t local = get_u16(c + 12);
    if (total == local) return fn(ud, get_i64(c), c + CELL_HDR, total);
    uint8_t *data = xmalloc(total + 1), ovf[PAGE_SIZE];
    PageNo next = get_u32(c + CELL_HDR + local);
    memcpy(data, c + CELL_HDR, local);
    size_t have = local;
    bool ok = true;
    while (ok && have < total) {
        if (!next || !pager_read(p, next, ovf)) {
            ok = false;
        } else {
            if (mark) pager_mark_used(p, next);
            size_t take = total - have < OVF_DATA ? total - have : OVF_DATA;
            memcpy(data + have, ovf + 4, take);
            have += take;
            next = get_u32(ovf);
        }
    }
    if (ok) ok = fn(ud, get_i64(c), data, total);
    free(data);
    return ok;
}

bool bt_get(Pager *p, PageNo root, int64_t rowid, BtVisit fn, void *ud) {
    PageNo pg = root;
    for (int depth = 0; pg && depth <= MAX_DEPTH; depth++) {
        uint8_t buf[PAGE_SIZE];
        if (!pager_read(p, pg, buf)) return false;
        size_t cnt = get_u16(buf + 2);
        if (buf[0] == INTERIOR) {
            PageNo next = 0;
            for (size_t i = 0; i < cnt && !next; i++) {
                if (HDR + (i + 1) * ENTRY > PAGE_SIZE) return false;
                if (get_i64(buf + HDR + i * ENTRY + 4) >= rowid) next = get_u32(buf + HDR + i * ENTRY);
            }
            if (!next) return true; /* above every rowid */
            pg = next;
            continue;
        }
        if (buf[0] != LEAF) return false;
        size_t off = HDR;
        for (size_t i = 0; i < cnt; i++) {
            if (off + CELL_HDR > PAGE_SIZE) return false;
            const uint8_t *c = buf + off;
            size_t size = cell_size(c);
            if (off + size > PAGE_SIZE || get_u16(c + 12) > get_u32(c + 8)) return false;
            if (get_i64(c) == rowid) return visit_cell(p, c, false, fn, ud);
            off += size;
        }
        return true;
    }
    return pg == 0;
}

static bool scan_node(Pager *p, PageNo pg, bool mark, BtVisit fn, void *ud, int depth) {
    if (depth > MAX_DEPTH) return false;
    uint8_t buf[PAGE_SIZE];
    if (!pager_read(p, pg, buf)) return false;
    if (mark) pager_mark_used(p, pg);
    size_t cnt = get_u16(buf + 2);
    if (buf[0] == INTERIOR) {
        for (size_t i = 0; i < cnt; i++) {
            if (HDR + (i + 1) * ENTRY > PAGE_SIZE) return false;
            if (!scan_node(p, get_u32(buf + HDR + i * ENTRY), mark, fn, ud, depth + 1)) return false;
        }
        return true;
    }
    if (buf[0] != LEAF) return false;
    size_t off = HDR;
    for (size_t i = 0; i < cnt; i++) {
        if (off + CELL_HDR > PAGE_SIZE) return false;
        const uint8_t *c = buf + off;
        uint32_t total = get_u32(c + 8);
        uint16_t local = get_u16(c + 12);
        size_t size = cell_size(c);
        if (off + size > PAGE_SIZE || local > total) return false;
        if (!visit_cell(p, c, mark, fn, ud)) return false;
        off += size;
    }
    return true;
}

bool bt_scan(Pager *p, PageNo root, bool mark, BtVisit fn, void *ud) {
    return root == 0 || scan_node(p, root, mark, fn, ud, 0);
}

static bool free_node(Pager *p, PageNo pg, int depth) {
    if (depth > MAX_DEPTH) return false;
    uint8_t buf[PAGE_SIZE];
    if (!pager_read(p, pg, buf)) return false;
    pager_free(p, pg);
    size_t cnt = get_u16(buf + 2);
    if (buf[0] == INTERIOR) {
        for (size_t i = 0; i < cnt && HDR + (i + 1) * ENTRY <= PAGE_SIZE; i++) {
            if (!free_node(p, get_u32(buf + HDR + i * ENTRY), depth + 1)) return false;
        }
        return true;
    }
    size_t off = HDR;
    for (size_t i = 0; i < cnt && off + CELL_HDR <= PAGE_SIZE; i++) {
        const uint8_t *c = buf + off;
        uint16_t local = get_u16(c + 12);
        if (get_u32(c + 8) > local && !free_overflow(p, get_u32(c + CELL_HDR + local))) return false;
        off += cell_size(c);
    }
    return true;
}

bool bt_free(Pager *p, PageNo root) { return root == 0 || free_node(p, root, 0); }
