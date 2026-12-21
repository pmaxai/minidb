/* PRAGMA integrity_check: every page of the file is either part of what
 * the newest generation reaches (trees, catalog records, the root record,
 * the free list's own pages) or listed as free, never both; the trees
 * are sound; and each table's rows can be decoded. */
#include "store.h"

#include "btree.h"
#include "catrec.h"
#include "exec_int.h"
#include "store_write.h"
#include "strbuf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

enum { UNSEEN = 0, USED = 1, FREE = 2 };

typedef struct Marks {
    uint8_t *mark; /* per page */
    uint32_t n;
    StrBuf *sb;
    int left;      /* problems that may still be reported */
} Marks;

static void problem(Marks *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void problem(Marks *m, const char *fmt, ...) {
    if (m->left-- <= 0) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    sb_printf(m->sb, "%s\n", buf);
}

static void mark_free(void *ud, PageNo n, bool used) {
    Marks *m = ud;
    if (n < 2 || n >= m->n) problem(m, "the free list names page %u, which is out of range", n);
    else if (m->mark[n] != UNSEEN) problem(m, "page %u is %s twice", n, used || m->mark[n] == USED ? "used" : "free");
    else m->mark[n] = used ? USED : FREE;
}

/* A page of a tree or catalog record; false if it was reached before (by
 * another branch). */
static bool mark_used(void *ud, PageNo n) {
    Marks *m = ud;
    if (n >= m->n) return true; /* (reported by the walk) */
    if (m->mark[n] == FREE) problem(m, "page %u is in use and in the free list", n);
    if (m->mark[n] == USED) return false;
    m->mark[n] = USED;
    return true;
}

static void check_branch(Db *db, Branch *b, Marks *m) {
    if (!store_branch_trees(db->pager, &db->view, b)) {
        problem(m, "branch %s: its catalog record is damaged", b->name);
        return;
    }
    PageNo c = b->cat_root;
    for (uint32_t left = b->cat_len; c && left;) {
        const uint8_t *p = pager_page(db->pager, c);
        if (!p) break;
        mark_used(m, c);
        c = pg_aux(p);
        left -= left < CHAIN_DATA ? left : CHAIN_DATA;
    }
    for (size_t i = 0; i < b->ntrees; i++) {
        const DirEntry *e = &b->trees[i];
        BtTree t = {e->root, e->root_gen, e->rows};
        const char *bad = bt_check(db->pager, &t, db->view.gen, mark_used, m);
        if (bad) problem(m, "branch %s, table %llu: %s", b->name, (unsigned long long)e->uid, bad);
    }
}

void store_check(Db *db, StrBuf *sb, int max) {
    if (!db->pager) return;
    Marks m = {.n = db->view.page_count, .sb = sb, .left = max};
    m.mark = xcalloc((size_t)m.n + 1, 1);
    if (!pager_each_page(db->pager, &db->view, mark_free, &m)) problem(&m, "the free list is damaged");
    for (size_t i = 0; i < db->branches.len; i++) check_branch(db, db->branches.items[i], &m);
    size_t lost = 0;
    for (uint32_t p = 2; p < m.n; p++) lost += m.mark[p] == UNSEEN;
    if (lost) problem(&m, "%zu pages are neither in use nor free", lost);
    free(m.mark);
}
