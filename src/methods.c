/* Method registry: see methods.h. */
#include "methods.h"
#include "distance.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#include "util.h"

typedef struct MethodInfo {
    const char *area;
    const char *name;
    const char *note;
} MethodInfo;

static const MethodInfo methods[] = {
    {"vector_index", "ivf_rank", "the ivf_est lists read as far as ivf_est reads them below recall 1, but the k-th distance taken from the short codes' bounds and exact distances only for the best few rows by the codes' estimates (3k, 5k at 0.99+); exact at recall 1"},
    {"vector_index", "ivf_est", "the ivf lists, read in order of how likely they hold near rows; below recall 1 the search stops when few of the nearest rows can be expected in the rest (statistics of the rows' spread around their centroids, measured at build); exact at recall 1"},
    {"vector_index", "ivf", "inverted file: about sqrt(n) k-means lists searched nearest first with a triangle-inequality bound, so answers stay exact; much faster on clustered data, as slow as flat when the query is far from every cluster"},
    {"vector_index", "ivf_probe", "the ivf lists, searched approximately below recall 1: only the nearest nprobe lists, nprobe chosen per recall target and filter from a recall curve measured at build on sample rows; exact at recall 1"},
    {"vector_index", "flat", "exact scan of every vector on all cores; no build time; best for small tables and for queries far from every cluster"},
    {"vector_scan", "clusters", "like sq8, and tables of 16384+ vectors are clustered while they are loaded: an exact search without an index (cosine) reads the lists that can hold near rows, all rows only if the query is far from every cluster"},
    {"vector_scan", "sq8", "scans read int8 copies of the vectors (built on first use) with exact error bounds, then exact distances only for rows that can reach the top k: a quarter of the bytes per row"},
    {"vector_scan", "f32", "scans compute every exact distance from the stored 32-bit vectors"},
    {"list_codes", "centred", "the lists of a vector index keep their rows' int8 codes and, for every row, how much of what they miss lies along its list's centroid: the bound is narrower the more of the query lies along the centroid too, so fewer rows need their exact distance"},
    {"list_codes", "int8", "the same codes alone: in an exact search a row's bound is as wide as what its codes miss is long"},
    {"filter_scan", "columns", "WHERE's terms on columns and constants, alone and under AND, OR, NOT, IN and BETWEEN, read contiguous copies of the columns (built on first use), and so do expressions over one table (json_extract(meta, '$.lang'), lower(name), LIKE …) once they were worked out for a table's worth of rows: their values are kept as such copies; other rows and terms as rows"},
    {"filter_scan", "stored", "as columns, without copies of the values of expressions"},
    {"filter_scan", "rows", "WHERE terms read each row's values (row blocks)"},
    {"vector_text", "digits", "a vector's numbers as text by integer arithmetic: the digits of a 32-bit float from 128-bit integers, the same bytes as printf writes (\"%.9g\" in a row, the fewest digits that read back in a text); numbers below 1.1e-22 as printf"},
    {"vector_text", "printf", "a vector's numbers written by the C library: one snprintf per number in a row, up to nine snprintf and strtod per number in a text"},
    {"first_use", "ahead", "what a table's first statements would have to make is there before them: rows appended in rowid order are known to be in order from the first row on, and the column copies of large tables are made when no input has come for 100 ms after rows changed"},
    {"first_use", "lazy", "the first lookup by rowid reads every row to see whether they are in order, and the first statement that filters or groups by a column makes its copy"},
    {"index_numbers", "idle", "what CREATE VECTOR INDEX of the default method measures on the lists of a bulk load (the estimate's numbers, ivf_rank's slacks) is measured when no input has come for 100 ms after the load; the index, or the first search below recall 1, takes them over"},
    {"index_numbers", "create", "CREATE VECTOR INDEX measures them, or the first search that needs them"},
    {"distance", "scalar_f64", "reference loop in 64-bit floats"},
    {"distance", "avx2_f64", "AVX2 + FMA, 4 doubles per register"},
    {"distance", "avx512_f32b", "avx2_f32b with 16 lanes (AVX-512F), blocks of 64; when the processor has AVX-512"},
    {"distance", "avx2_f32b", "AVX2 + FMA; products (cosine) and squared differences (L2) summed in floats over blocks of 32, blocks in doubles; default when the processor has AVX2"},
    {"distance", "neon_f32b", "NEON, summed like avx2_f32b; default on ARM64"},
    {"embed_queries", "together", "the texts of embed('…') calls in SELECTs that wait in the input together are made in one batch by the first that asks, with the threads that ask meanwhile: a transformer model's weights pass once for all of them; the same vectors"},
    {"embed_queries", "single", "every statement makes the vector of its own embed() call"},
    {"embed", "bert_amx8", "transformer models with weights and inputs in 8 bits, on AMX tiles; as bert_int8 on processors without them"},
    {"embed", "bert_int8", "the same 8-bit products with the vector instructions (AVX-512 VNNI, AVX2, NEON), attention in f32"},
    {"embed", "bert_amx", "like bert_f32, but the matrix products on AMX tiles in bf16 (sums in f32) when the processor has AMX-BF16, else bert_f32"},
    {"embed", "bert_f32", "transformer models in f32: the texts of one statement on 2 threads, else big matrix products split; fast AVX2 GELU"},
    {"embed", "bert_f32_1thread", "the same on one thread"},
    {"embed", "bert_f32_erff", "like bert_f32, but GELU with the C library's erff"},
    {"commits", "wide", "as grouped, and a group of fewer than 32 statements lasts up to 100 ms, of statements of up to 20 ms and 1 MB of text each: INSERTs of many rows, of vectors or of texts with their embed() that wait in the input share a sync, too"},
    {"commits", "grouped", "short INSERT, UPDATE and DELETE statements outside a transaction that wait in the input one after the other are written to the file with one sync; their answers are printed after it (statements of up to 1 ms and 16 KB, groups of up to 2 ms)"},
    {"commits", "single", "a sync for every such statement"},
    {"text_index", "postings", "fts5 tables: term -> rows posting lists built on first use per table version; MATCH reads only candidate rows, bm25 statistics from the postings"},
    {"text_index", "scan", "fts5 tables: MATCH and bm25 tokenize every row per query"},
    {"row_write", "cells", "a commit encodes a changed row that fits a leaf as the finished cell at once (one size pass, one reserve), and the tree takes it as it is; the file is the same byte for byte"},
    {"row_write", "values", "a commit encodes a row's values into the batch, and the tree makes a cell of them (an allocation and a copy a row)"},
    {"statements", "batched", "as ahead, and the answers of SELECTs that run side by side are handed to the client in batches (more of them the longer the statements take, at most MINIDB_STATEMENTS_BATCH, default 64, or after MINIDB_STATEMENTS_BATCH_US microseconds, default 4000, and always when no statement waits to be begun or the program waits for the client): every answer written wakes the client on a core that a statement is running on; the input pipe is widened to 1 MB as soon as a read comes back full"},
    {"statements", "ahead", "as parallel, and the statement that waits next in the input is parsed by a second thread while the one before it runs (statements of MINIDB_STATEMENTS_AHEAD_MIN bytes or more, default 4096, that are not SELECTs: INSERTs of many literal rows; their input is read 1 MB at a time)"},
    {"statements", "parallel", "SELECTs that wait in the input together (a client that does not wait for each answer) run on all cores at once, each on a session of its own over the same tables; answers in input order; anything else runs alone, after all before it (--json; statements shorter than MINIDB_STATEMENTS_MIN_US, default 20, stay serial)"},
    {"statements", "serial", "one statement after the other on one thread"},
    {"worker_wake", "kernel", "a thread that runs statements next to the main thread (area statements) wakes on the core the kernel chooses"},
    {"worker_wake", "apart", "before the first statement of a run after a wait for input is handed out, every sleeping statement thread is sent to a core of its own, none to the main thread's (its affinity, which it takes back as soon as it runs; Linux): the kernel wakes a thread on the core it ran on last or on the waker's unless it sees an idle one, and a virtual machine's core that has halted does not count as idle, so after a pause the thread often waited about 1 ms behind the main thread with the other core asleep, in the first run of a process always"},
    {"worker_wake", "early", "as apart, and the first statements of a process that wait together run side by side at once when its statement threads are there already (they are made when the program waits for input after 5 ms of work): no statement is timed alone first, the first run judges them itself"},
};
#define NMETHODS (sizeof methods / sizeof *methods)

/* (The variables are read once: searches ask in every round of a join.) */
static const char *read_default(const char *area) {
    char env[64];
    snprintf(env, sizeof env, "MINIDB_%s", area);
    for (char *c = env; *c; c++) *c = (char)(*c >= 'a' && *c <= 'z' ? *c - 32 : *c);
    const char *v = getenv(env);
    if (v && *v) return v;
    if (strcmp(area, "distance") == 0) return distance_default_name();
    for (size_t i = 0; i < NMETHODS; i++) {
        if (strcmp(methods[i].area, area) == 0) return methods[i].name;
    }
    return "";
}

const char *default_method(const char *area) {
    static _Atomic(const char *) known[NMETHODS];
    for (size_t i = 0; i < NMETHODS; i++) {
        if (strcmp(methods[i].area, area) != 0) continue;
        const char *v = atomic_load_explicit(&known[i], memory_order_relaxed);
        if (!v) atomic_store_explicit(&known[i], v = read_default(area), memory_order_relaxed);
        return v;
    }
    return read_default(area);
}

bool first_use_ahead(void) {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        v = strcmp(default_method("first_use"), "lazy") != 0;
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

const char *method_find(const char *area, const char *name) {
    for (size_t i = 0; i < NMETHODS; i++) {
        if (strcmp(methods[i].area, area) == 0 &&
            ascii_casecmp_n(methods[i].name, strlen(methods[i].name), name, strlen(name)) == 0) {
            return methods[i].name;
        }
    }
    return NULL;
}

Table *methods_table(void) {
    Table *mt = table_new("minidb_methods");
    table_add_column(mt, "area", "TEXT");
    table_add_column(mt, "name", "TEXT");
    table_add_column(mt, "is_default", "INTEGER");
    table_add_column(mt, "note", "TEXT");
    for (size_t i = 0; i < NMETHODS; i++) {
        const MethodInfo *m = &methods[i];
        if (strcmp(m->area, "distance") == 0 && !distance_available(m->name)) continue; /* not on this processor */
        Value vals[4] = {v_text(m->area, (uint32_t)strlen(m->area)),
                         v_text(m->name, (uint32_t)strlen(m->name)),
                         v_int(strcmp(default_method(m->area), m->name) == 0),
                         v_text(m->note, (uint32_t)strlen(m->note))};
        table_insert(mt, vals);
    }
    return mt;
}
