#!/usr/bin/env python3
"""minidb benchmarks (SPEC "Speed").

Usage:
  python3 tests/bench.py [--quick] [--only NAME,...] [--skip NAME,...] [--csv FILE] [--list] [--bin PROGRAM]

Benchmarks run in groups. Each group starts one `./minidb --json` process (on a database
file once stage 6 works, in memory before that), loads its data in an untimed setup part,
and then runs each benchmark's measured part. Only measured parts are timed, from sending
the first statement to receiving the last result, and every answer is checked.

Test data is generated once and cached in /tmp/minidb-bench-data. A small C helper,
compiled on first use, generates the vectors and computes exact answers.
"""
import argparse
import csv
import hashlib
import json
import math
import os
import platform
import queue
import random
import shutil
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
DATA_ROOT = os.path.join(tempfile.gettempdir(), "minidb-bench-data")
DIMS = 384
MEASURE_LIMIT = 60.0
BUILD_LIMIT = 300.0
SETUP_LIMIT = 1200.0
RECALL_NEEDED = 0.95

SIZES = {
    "full": dict(vectors=200_000, exact_queries=10, index_queries=100, filter_queries=50, extra_batches=10,
                 extra_size=1000, kw_docs=200_000, kw_queries=200, hybrid_queries=30, rows=1_000_000,
                 lookups=50_000, ranges=1000, joins=100, groups=5, single=10_000, embed_texts=2000,
                 embed_queries=20, opens=5, scale_vectors=1_000_000, scale_queries=50, server_rows=100_000,
                 server_latency=10_000, server_lookups=20_000, server_commits=300),
    "quick": dict(vectors=20_000, exact_queries=5, index_queries=30, filter_queries=15, extra_batches=2,
                  extra_size=500, kw_docs=20_000, kw_queries=50, hybrid_queries=10, rows=100_000,
                  lookups=5_000, ranges=100, joins=20, groups=3, single=1000, embed_texts=200,
                  embed_queries=10, opens=3, scale_vectors=100_000, scale_queries=20, server_rows=20_000,
                  server_latency=2000, server_lookups=4000, server_commits=60),
}

BENCHMARKS = [
    ("vec_exact", "search", "exact top-10 search, no index"),
    ("vec_index_build", "search", "building the default vector index"),
    ("vec_index_query", "search", "top-10 search with the index"),
    ("vec_filter50", "search", "indexed top-10 search, filter keeps about 50%"),
    ("vec_filter1", "search", "indexed top-10 search, filter keeps about 1%"),
    ("vec_index_insert", "search", "inserting vectors in batches into the indexed table"),
    ("embed_query_*", "search", "turning a short query into a vector, per model"),
    ("embed_docs_*", "search", "storing texts in a table with a generated embed() column, per model"),
    ("keyword", "search", "keyword search with ORDER BY rank LIMIT 10"),
    ("hybrid", "search", "the stage 8 hybrid search, including embed() of the query"),
    ("load_rows", "other", "loading rows in one transaction"),
    ("single_inserts", "other", "single-row inserts, each in its own transaction"),
    ("pk_lookup", "other", "lookups by primary key"),
    ("index_lookup", "other", "lookups by an indexed column"),
    ("range", "other", "range queries and ORDER BY … LIMIT that can use an index"),
    ("join3", "other", "joins of three tables with indexes"),
    ("group_by", "other", "GROUP BY over the whole table"),
    ("open_query", "other", "starting on an existing database and answering a first query"),
    ("open_embed", "search", "starting on an existing database and answering a first embed()"),
    ("pk_lookup_prepared", "other", "lookups by primary key through a prepared statement (--requests)"),
    ("server_lookup", "other", "server (stage 16): lookups by primary key, one at a time, one client"),
    ("server_lookup_1", "other", "server: pipelined lookups from 1 client"),
    ("server_lookup_8", "other", "server: pipelined lookups from 8 clients at once (8 times as many)"),
    ("server_commit_1", "other", "server: single-row inserts, each its own transaction, 1 client"),
    ("server_commit_8", "other", "server: the same from 8 clients at once (8 times as many)"),
    ("vec1m_scan", "search", "1M vectors: exact top-10 search without an index"),
    ("vec1m_build", "search", "1M vectors: building the default vector index"),
    ("vec1m_r95*", "search", "1M vectors: top-10 with the index at recall target 0.95 (_f10, _f1, _f01: filters "
                              "keeping 10%, 1%, 0.1%)"),
    ("vec1m_r99*", "search", "1M vectors: the same at recall target 0.99"),
    ("vec1m_exact*", "search", "1M vectors: the same with PRAGMA vector_recall = 1 (must be exact)"),
]

WORDS_EN = ("time year people way day man thing woman life child world school state family student group "
            "country problem hand part place case week company system program question work government number "
            "night point home water room mother area money story fact month lot right study book eye job word "
            "business issue side kind head house service friend father power hour game line end member law car "
            "city community name president team minute idea kid body information back parent face others level "
            "office door health person art war history party result change morning reason research girl guy moment "
            "air teacher force education good new first last long great little own other old big high different "
            "small large next early young important few public bad same able make know take see come think look "
            "want give use find tell ask seem feel try leave call keep let begin help show hear play run move live "
            "believe bring happen write provide sit stand lose pay meet include continue set learn lead understand "
            "watch follow stop create speak read spend grow open walk win offer remember love consider appear buy "
            "wait serve die send expect build stay fall cut reach kill remain parcel delivery lost order refund").split()

HELPER_C = r"""
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t st;
static uint64_t next64(void) {
    uint64_t z = (st += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static double unif(void) { return (double)(next64() >> 11) * (1.0 / 9007199254740992.0); }
static double gauss(void) {
    double u1 = unif(), u2 = unif();
    if (u1 < 1e-300) u1 = 1e-300;
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}

/* gen OUT N D SEED STREAM: clustered vectors of length 1, 300 centres from SEED */
static int gen(const char *out, long n, int d, uint64_t seed, uint64_t stream) {
    const int C = 300;
    float *cent = malloc(sizeof(float) * (size_t)C * d);
    float *v = malloc(sizeof(float) * d);
    if (!cent || !v) return 1;
    st = seed;
    for (long i = 0; i < (long)C * d; i++) cent[i] = (float)gauss();
    st = seed * 1000003ULL + stream * 7919ULL + 1;
    FILE *f = fopen(out, "wb");
    if (!f) return 1;
    for (long i = 0; i < n; i++) {
        int c = (int)(next64() % C);
        double norm = 0;
        for (int j = 0; j < d; j++) { double x = cent[(long)c * d + j] + 0.45 * gauss(); v[j] = (float)x; norm += x * x; }
        norm = sqrt(norm);
        for (int j = 0; j < d; j++) v[j] = (float)(v[j] / norm);
        if (fwrite(v, sizeof(float), d, f) != (size_t)d) return 1;
    }
    fclose(f);
    free(cent); free(v);
    return 0;
}

static float *load(const char *path, long count, int d) {
    float *p = malloc(sizeof(float) * (size_t)count * d);
    FILE *f = fopen(path, "rb");
    if (!p || !f) return NULL;
    if (fread(p, sizeof(float), (size_t)count * d, f) != (size_t)count * d) return NULL;
    fclose(f);
    return p;
}

/* truth BASE N D QUERIES M K FILTER: exact top-K by cosine distance;
   FILTER 0 all, 1 n%100<50, 2 n%100==7, 3 n%100<10, 4 n%1000==7 */
static int truth(const char *base, long n, int d, const char *qpath, long m, int k, int filter) {
    float *b = load(base, n, d), *q = load(qpath, m, d);
    double *bn = malloc(sizeof(double) * n);
    long *ids = malloc(sizeof(long) * k);
    double *ds = malloc(sizeof(double) * k);
    if (!b || !q || !bn || !ids || !ds) return 1;
    for (long i = 0; i < n; i++) {
        double s = 0;
        for (int j = 0; j < d; j++) s += (double)b[i * d + j] * b[i * d + j];
        bn[i] = sqrt(s);
    }
    for (long qi = 0; qi < m; qi++) {
        const float *qv = q + qi * d;
        double qn = 0;
        for (int j = 0; j < d; j++) qn += (double)qv[j] * qv[j];
        qn = sqrt(qn);
        int have = 0;
        for (long i = 0; i < n; i++) {
            if (filter == 1 && i % 100 >= 50) continue;
            if (filter == 2 && i % 100 != 7) continue;
            if (filter == 3 && i % 100 >= 10) continue;
            if (filter == 4 && i % 1000 != 7) continue;
            double dot = 0;
            const float *bv = b + i * d;
            for (int j = 0; j < d; j++) dot += (double)qv[j] * bv[j];
            double dist = 1.0 - dot / (qn * bn[i]);
            if (have < k || dist < ds[have - 1]) {
                int pos = have < k ? have++ : k - 1;
                while (pos > 0 && ds[pos - 1] > dist) { ds[pos] = ds[pos - 1]; ids[pos] = ids[pos - 1]; pos--; }
                ds[pos] = dist; ids[pos] = i;
            }
        }
        for (int j = 0; j < have; j++) printf(j ? " %ld" : "%ld", ids[j]);
        printf("\n");
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 7 && !strcmp(argv[1], "gen"))
        return gen(argv[2], atol(argv[3]), atoi(argv[4]), strtoull(argv[5], 0, 10), strtoull(argv[6], 0, 10));
    if (argc == 9 && !strcmp(argv[1], "truth"))
        return truth(argv[2], atol(argv[3]), atoi(argv[4]), argv[5], atol(argv[6]), atoi(argv[7]), atoi(argv[8]));
    fprintf(stderr, "usage: gen OUT N D SEED STREAM | truth BASE N D QUERIES M K FILTER\n");
    return 2;
}
"""


# ---------------------------------------------------------------- data

def helper():
    digest = hashlib.sha1(HELPER_C.encode()).hexdigest()[:12]
    exe = os.path.join(DATA_ROOT, f"bench_helper_{digest}")
    if not os.path.exists(exe):
        os.makedirs(DATA_ROOT, exist_ok=True)
        src = exe + ".c"
        with open(src, "w") as f:
            f.write(HELPER_C)
        cc = shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")
        if not cc:
            sys.exit("bench.py needs a C compiler (gcc or clang) for its data helper")
        subprocess.run([cc, "-O2", "-o", exe, src, "-lm"], check=True)
    return exe


def vectors_file(name, n, stream, seed=42):
    path = os.path.join(DATA_ROOT, f"{name}_{n}x{DIMS}_s{seed}_{stream}.f32")
    if not os.path.exists(path):
        tmp = path + ".part"
        subprocess.run([helper(), "gen", tmp, str(n), str(DIMS), str(seed), str(stream)], check=True)
        os.replace(tmp, path)
    return path


def read_vectors(path, count=None):
    with open(path, "rb") as f:
        data = f.read() if count is None else f.read(count * DIMS * 4)
    n = len(data) // (DIMS * 4)
    return [list(struct.unpack_from(f"<{DIMS}f", data, i * DIMS * 4)) for i in range(n)]


def truth(base, n, qpath, m, k, filt):
    with open(qpath, "rb") as f:
        qhash = hashlib.sha1(f.read()).hexdigest()
    key = hashlib.sha1(f"{os.path.basename(base)}|{n}|{qhash}|{m}|{k}|{filt}".encode()).hexdigest()[:16]
    cache = os.path.join(DATA_ROOT, f"truth_{key}.json")
    if os.path.exists(cache):
        with open(cache) as f:
            return json.load(f)
    out = subprocess.run([helper(), "truth", base, str(n), str(DIMS), qpath, str(m), str(k), str(filt)],
                         check=True, capture_output=True, text=True).stdout
    result = [[int(x) for x in line.split()] for line in out.strip().split("\n")] if out.strip() else []
    with open(cache, "w") as f:
        json.dump(result, f)
    return result


def vec_literal(v):
    return "vector('[" + ",".join("%.9g" % x for x in v) + "]')"


def sql_text(s):
    return "'" + s.replace("'", "''") + "'"


def pseudo_words(r, count):
    syll = ["ka", "lo", "mi", "ne", "ru", "sa", "ti", "vo", "ze", "pa", "do", "fe", "gu", "hi", "jo", "be",
            "ci", "da", "ma", "no", "po", "qu", "re", "su", "ta", "un", "va", "we", "xi", "yo"]
    words = set()
    while len(words) < count:
        words.add("".join(r.choice(syll) for _ in range(r.randint(2, 4))))
    return sorted(words)


def keyword_data(n_docs, n_queries, seed=7):
    r = random.Random(seed)
    vocab = pseudo_words(r, 3000)
    weights = [1.0 / (i + 1) ** 1.1 for i in range(len(vocab))]
    docs = [" ".join(r.choices(vocab, weights, k=r.randint(6, 16))) for _ in range(n_docs)]
    queries = []
    for i in range(n_queries):
        kind = i % 6
        w1, w2 = r.choice(vocab[20:600]), r.choice(vocab[20:600])
        if kind == 0:
            q = w1
        elif kind == 1:
            q = f"{w1} {r.choice(vocab[:100])}"
        elif kind == 2:
            q = f"{w1} OR {w2}"
        elif kind == 3:
            words = r.choice(docs).split()
            j = r.randrange(len(words) - 1)
            q = f'"{words[j]} {words[j + 1]}"'
        elif kind == 4:
            q = w1[:3] + "*"
        else:
            q = f"{r.choice(vocab[:50])} NOT {w2}"
        queries.append(q)
    return docs, queries


def english_texts(n, words, seed):
    r = random.Random(seed)
    return [" ".join(r.choice(WORDS_EN) for _ in range(words)) for _ in range(n)]


# ---------------------------------------------------------------- engine process

class EngineError(Exception):
    pass


class Engine:
    def __init__(self, binary, dbpath, env, workdir, requests=False):
        self.err_path = os.path.join(workdir, f"stderr_{time.time_ns()}.txt")
        self.err_file = open(self.err_path, "wb")
        cmd = [binary, "--requests" if requests else "--json"] + ([dbpath] if dbpath else [])
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err_file, env=env)
        self.q = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        self.dead = False

    def _read(self):
        for raw in self.p.stdout:
            self.q.put(raw)
        self.q.put(None)

    def run(self, statements, limit):
        """Send statements, wait for one result line each. Returns (seconds, parsed results)."""
        if self.dead:
            raise EngineError("the program is no longer running")
        payload = "".join(s if s.endswith("\n") else s + "\n" for s in statements).encode("utf-8")
        failure = []

        def write():
            try:
                self.p.stdin.write(payload)
                self.p.stdin.flush()
            except (BrokenPipeError, OSError) as e:
                failure.append(e)

        t0 = time.perf_counter()
        writer = threading.Thread(target=write, daemon=True)
        writer.start()
        results = []
        deadline = t0 + limit
        while len(results) < len(statements):
            try:
                raw = self.q.get(timeout=max(0.0, deadline - time.perf_counter()))
            except queue.Empty:
                self.kill()
                raise EngineError(f"timeout after {limit:.0f} s")
            if raw is None:
                self.dead = True
                raise EngineError(f"the program stopped (exit code {self.p.poll()}); {self.stderr_tail()}")
            line = raw.decode("utf-8", "replace").strip()
            if not line:
                continue
            try:
                results.append(json.loads(line))
            except ValueError:
                raise EngineError(f"output is not JSON: {line[:200]}")
        elapsed = time.perf_counter() - t0
        writer.join(timeout=5)
        return elapsed, results

    def stderr_tail(self):
        self.err_file.flush()
        try:
            with open(self.err_path, "rb") as f:
                return f.read()[-300:].decode("utf-8", "replace").strip() or "no error output"
        except OSError:
            return ""

    def kill(self):
        self.dead = True
        try:
            self.p.kill()
        except OSError:
            pass

    def close(self):
        try:
            self.p.stdin.close()
        except (BrokenPipeError, OSError):
            pass
        try:
            self.p.wait(timeout=60)
        except subprocess.TimeoutExpired:
            self.kill()
            self.p.wait()
        self.err_file.close()


def check_ok(results, what):
    for i, r in enumerate(results):
        if not isinstance(r, dict) or r.get("ok") is not True:
            msg = r.get("error", {}).get("message", r) if isinstance(r, dict) else r
            raise EngineError(f"{what}: statement {i + 1} failed: {str(msg)[:200]}")


# ---------------------------------------------------------------- the benchmark run

class Bench:
    def __init__(self, args):
        self.args = args
        self.size = dict(SIZES["quick" if args.quick else "full"])
        if args.scale:
            self.size = {k: max(1, int(v * args.scale)) for k, v in self.size.items()}
        self.binary = os.path.abspath(args.bin or os.path.join(REPO, "minidb"))
        self.env = dict(os.environ)
        self.results = []  # (name, seconds or None, status, detail)
        self.work = tempfile.mkdtemp(prefix="minidb-bench-run-")
        self.only = set(args.only.split(",")) if args.only else None
        self.skip = set(args.skip.split(",")) if args.skip else None
        self.file_mode = False
        self.transactions = False
        self.sql_db = None
        self.seed = args.seed

    def wanted(self, name):
        if self.skip and any(name == o or (o.endswith("*") and name.startswith(o[:-1])) or name.startswith(o + "_")
                             for o in self.skip):
            return False
        if not self.only:
            return True
        return any(name == o or (o.endswith("*") and name.startswith(o[:-1])) or name.startswith(o + "_")
                   for o in self.only)

    def record(self, name, seconds, status, detail=""):
        self.results.append((name, seconds, status, detail))
        shown = f"{seconds:9.3f} s" if seconds is not None else "         -  "
        print(f"  {name:<20} {shown}   {status}{('  ' + detail) if detail else ''}", flush=True)

    def engine(self, name):
        db = os.path.join(self.work, f"{name}.db") if self.file_mode else None
        return Engine(self.binary, db, self.env, self.work), db

    # -- probing what the engine can do

    def probe(self):
        db = os.path.join(self.work, "probe.db")
        e = None
        try:
            e = Engine(self.binary, db, self.env, self.work)
            e.run(["CREATE TABLE p (x INTEGER);", "INSERT INTO p VALUES (42);"], 30)
            e.close()
            e = Engine(self.binary, db, self.env, self.work)
            _, r2 = e.run(["SELECT x FROM p;", "BEGIN;", "COMMIT;"], 30)
            e.close()
            e = None
            self.file_mode = r2[0].get("rows") == [[42]]
            self.transactions = r2[1].get("ok") is True and r2[2].get("ok") is True
        except EngineError:
            self.file_mode = False
            if e:
                e.kill()

    def models(self):
        try:
            e, _ = self.engine("models")
            _, r = e.run(["SELECT name, dims, is_default FROM minidb_models;"], 60)
            e.close()
        except EngineError:
            return []
        if not r or r[0].get("ok") is not True:
            return []
        return [(row[0], int(row[1]), bool(row[2])) for row in r[0]["rows"]]

    # -- groups

    def group_vectors(self):
        names = ["vec_exact", "vec_index_build", "vec_index_query", "vec_filter50", "vec_filter1", "vec_index_insert"]
        if not any(self.wanted(n) for n in names):
            return
        S = self.size
        n = S["vectors"]
        base = vectors_file("base", n, 1, 42 + self.seed)
        qfile = vectors_file("queries", 200, 2, 42 + self.seed)
        queries = read_vectors(qfile)
        extras = [vectors_file(f"extra{b}", S["extra_size"], 10 + b, 42 + self.seed) for b in range(S["extra_batches"])]
        try:
            e, _ = self.engine("vectors")
            _, r = e.run([f"CREATE TABLE docs (id INTEGER, cat INTEGER, emb VECTOR({DIMS}));",
                          f"INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors({sql_text(base)}, {DIMS});"],
                         SETUP_LIMIT)
            check_ok(r, "setup")
        except EngineError as ex:
            for name in names:
                self.record(name, None, "error", f"setup: {ex}")
            e.kill()
            return
        try:
            def search(name, count, filt, where, exact):
                if not self.wanted(name):
                    return
                qs = queries[:count]
                expected = truth(base, n, qfile, count, 10, filt)
                stmts = [f"SELECT id FROM docs{where} ORDER BY vec_distance_cosine(emb, {vec_literal(q)}) LIMIT 10;"
                         for q in qs]
                secs, res = e.run(stmts, MEASURE_LIMIT)
                check_ok(res, name)
                recalls = []
                for exp, got in zip(expected, res):
                    ids = {row[0] for row in got["rows"]}
                    recalls.append(len(ids & set(exp)) / len(exp) if exp else 1.0)
                avg = sum(recalls) / len(recalls)
                if exact:
                    self.record(name, secs, "ok" if avg == 1.0 else "wrong", f"{count} queries"
                                + ("" if avg == 1.0 else f", recall {avg:.3f} (exact search must be exact)"))
                else:
                    good = avg >= RECALL_NEEDED
                    self.record(name, secs, "ok" if good else "too inexact",
                                f"{count} queries, recall {avg:.3f}" + ("" if good else f" < {RECALL_NEEDED}"))

            run_part(self, "vec_exact", lambda: search("vec_exact", S["exact_queries"], 0, "", True))
            if self.wanted("vec_index_build") or any(self.wanted(x) for x in names[2:]):
                def build():
                    secs, res = e.run(["CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;"], BUILD_LIMIT)
                    check_ok(res, "vec_index_build")
                    self.record("vec_index_build", secs, "ok", f"{n} vectors")
                run_part(self, "vec_index_build", build)
            run_part(self, "vec_index_query", lambda: search("vec_index_query", S["index_queries"], 0, "", False))
            run_part(self, "vec_filter50", lambda: search("vec_filter50", S["filter_queries"], 1, " WHERE cat < 50", False))
            run_part(self, "vec_filter1", lambda: search("vec_filter1", S["filter_queries"], 2, " WHERE cat = 7", False))

            def insert():
                stmts = []
                for b, path in enumerate(extras):
                    off = 10_000_000 + b * 100_000
                    stmts.append(f"INSERT INTO docs (id, cat, emb) SELECT n + {off}, (n + {off}) % 100, v "
                                 f"FROM read_vectors({sql_text(path)}, {DIMS});")
                secs, res = e.run(stmts, MEASURE_LIMIT)
                check_ok(res, "vec_index_insert")
                sample = read_vectors(extras[-1], 20)
                off = 10_000_000 + (len(extras) - 1) * 100_000
                _, res2 = e.run([f"SELECT id FROM docs ORDER BY vec_distance_cosine(emb, {vec_literal(v)}) LIMIT 1;"
                                 for v in sample], MEASURE_LIMIT)
                check_ok(res2, "vec_index_insert check")
                found = sum(1 for i, r in enumerate(res2) if r["rows"] and r["rows"][0][0] == off + i) / len(sample)
                good = found >= RECALL_NEEDED
                self.record("vec_index_insert", secs, "ok" if good else "too inexact",
                            f"{len(extras) * S['extra_size']} vectors; new rows found: {found:.2f}")
            if self.wanted("vec_index_insert"):
                run_part(self, "vec_index_insert", insert)
        finally:
            e.close()

    def group_embed(self, models):
        if not any(self.wanted(f"embed_query_{m}") or self.wanted(f"embed_docs_{m}") for m, _, _ in models) \
                and not self.wanted("embed_query") and not self.wanted("embed_docs"):
            return
        if not models:
            for name in ("embed_query", "embed_docs"):
                if self.wanted(name):
                    self.record(name, None, "skipped", "no models (needs stage 7)")
            return
        S = self.size
        queries = english_texts(S["embed_queries"], 6, seed=11 + self.seed)
        texts = english_texts(S["embed_texts"], 100, seed=12 + self.seed)
        for model, dims, _ in models:
            try:
                e, _ = self.engine(f"embed_{model}")
                _, r = e.run([f"SELECT embed('warm up', {sql_text(model)});",
                              f"CREATE TABLE texts (id INTEGER PRIMARY KEY, body TEXT, v VECTOR({dims}) "
                              f"GENERATED ALWAYS AS (embed(body, {sql_text(model)})) STORED);"], SETUP_LIMIT)
                check_ok(r, "setup")
            except EngineError as ex:
                self.record(f"embed_query_{model}", None, "error", f"setup: {ex}")
                self.record(f"embed_docs_{model}", None, "error", f"setup: {ex}")
                e.kill()
                continue
            try:
                def q_part():
                    secs, res = e.run([f"SELECT embed({sql_text(q)}, {sql_text(model)});" for q in queries], MEASURE_LIMIT)
                    check_ok(res, "embed_query")
                    bad = [r for r in res if not (r["rows"] and isinstance(r["rows"][0][0], dict)
                                                  and len(r["rows"][0][0].get("vector", [])) == dims)]
                    self.record(f"embed_query_{model}", secs / len(queries), "ok" if not bad else "wrong",
                                f"per query, average of {len(queries)}" + (f"; {len(bad)} results are not "
                                                                         f"{dims}-dim vectors" if bad else ""))
                if self.wanted(f"embed_query_{model}") or self.wanted("embed_query"):
                    run_part(self, f"embed_query_{model}", q_part)

                def d_part():
                    stmts = []
                    for start in range(0, len(texts), 100):
                        chunk = texts[start:start + 100]
                        stmts.append("INSERT INTO texts (body) VALUES " + ", ".join(f"({sql_text(t)})" for t in chunk) + ";")
                    secs, res = e.run(stmts, MEASURE_LIMIT * 5)
                    check_ok(res, "embed_docs")
                    _, chk = e.run(["SELECT count(*), sum(vec_dims(v)) FROM texts;"], MEASURE_LIMIT)
                    check_ok(chk, "embed_docs check")
                    good = chk[0]["rows"] == [[len(texts), len(texts) * dims]]
                    self.record(f"embed_docs_{model}", secs, "ok" if good else "wrong",
                                f"{len(texts)} texts of 100 words" + ("" if good else f"; check gave {chk[0]['rows']}"))
                if self.wanted(f"embed_docs_{model}") or self.wanted("embed_docs"):
                    run_part(self, f"embed_docs_{model}", d_part)
            finally:
                e.close()

    def group_keyword(self, models):
        if not (self.wanted("keyword") or self.wanted("hybrid")):
            return
        S = self.size
        n = S["kw_docs"]
        docs, all_queries = keyword_data(n, S["kw_queries"] + S["hybrid_queries"], seed=7 + self.seed)
        queries, hybrid_queries = all_queries[:S["kw_queries"]], all_queries[S["kw_queries"]:]
        ref = sqlite3.connect(":memory:")
        ref.execute("CREATE VIRTUAL TABLE docs_fts USING fts5(body)")
        ref.executemany("INSERT INTO docs_fts (rowid, body) VALUES (?, ?)", ((i + 1, d) for i, d in enumerate(docs)))
        try:
            e, _ = self.engine("keyword")
            stmts = ["CREATE VIRTUAL TABLE docs_fts USING fts5(body);"]
            for start in range(0, n, 500):
                stmts.append("INSERT INTO docs_fts (rowid, body) VALUES " + ", ".join(
                    f"({i + 1}, {sql_text(docs[i])})" for i in range(start, min(n, start + 500))) + ";")
            _, r = e.run(stmts, SETUP_LIMIT)
            check_ok(r, "setup")
        except EngineError as ex:
            for name in ("keyword", "hybrid"):
                if self.wanted(name):
                    self.record(name, None, "error", f"setup (needs stage 8): {ex}")
            e.kill()
            return
        try:
            def kw_part():
                secs, res = e.run([f"SELECT rowid FROM docs_fts WHERE docs_fts MATCH {sql_text(q)} ORDER BY rank LIMIT 10;"
                                   for q in queries], MEASURE_LIMIT)
                check_ok(res, "keyword")
                wrong = 0
                for q, got in zip(queries, res):
                    exp = [s for (s,) in ref.execute("SELECT bm25(docs_fts) FROM docs_fts WHERE docs_fts MATCH ? ORDER BY rank LIMIT 10", (q,))]
                    scores = []
                    for row in got["rows"]:
                        hit = ref.execute("SELECT bm25(docs_fts) FROM docs_fts WHERE docs_fts MATCH ? AND rowid = ?", (q, row[0])).fetchone()
                        scores.append(hit[0] if hit else None)
                    if None in scores or len(scores) != len(exp) or any(
                            abs(a - b) > 1e-6 * max(1.0, abs(a)) for a, b in zip(sorted(scores), sorted(exp))):
                        wrong += 1
                self.record("keyword", secs, "ok" if not wrong else "wrong",
                            f"{len(queries)} queries over {n} documents" + (f"; {wrong} wrong" if wrong else ""))
            if self.wanted("keyword"):
                run_part(self, "keyword", kw_part)
            if self.wanted("hybrid"):
                run_part(self, "hybrid", lambda: self.hybrid(e, ref, docs, hybrid_queries, models))
        finally:
            e.close()

    def hybrid(self, e, ref, docs, queries, models):
        default = [m for m in models if m[2]]
        if not default:
            self.record("hybrid", None, "skipped", "no default model (needs stage 7)")
            return
        if default[0][1] != DIMS:
            self.record("hybrid", None, "skipped", f"the default model must make {DIMS}-dimensional vectors")
            return
        n = len(docs)
        base = vectors_file("base", self.size["vectors"], 1, 42 + self.seed)
        _, r = e.run([f"CREATE TABLE hdocs (id INTEGER, emb VECTOR({DIMS}));",
                      f"INSERT INTO hdocs (id, emb) SELECT n + 1, v FROM read_vectors({sql_text(base)}, {DIMS}) WHERE n < {n};",
                      "CREATE VECTOR INDEX hdocs_emb ON hdocs (emb) METRIC cosine;"], SETUP_LIMIT)
        check_ok(r, "hybrid setup")
        _, qv = e.run([f"SELECT embed({sql_text(q)});" for q in queries], MEASURE_LIMIT)
        check_ok(qv, "hybrid query vectors")
        qpath = os.path.join(self.work, "hybrid_queries.f32")
        with open(qpath, "wb") as f:
            for res in qv:
                f.write(struct.pack(f"<{DIMS}f", *res["rows"][0][0]["vector"]))
        vec_top = truth(base, n, qpath, len(queries), 50, 0)
        template = ("WITH kw AS (SELECT id, row_number() OVER (ORDER BY s) AS r FROM (SELECT rowid AS id, rank AS s "
                    "FROM docs_fts WHERE docs_fts MATCH {q} ORDER BY rank LIMIT 50)), mv AS (SELECT id, row_number() OVER "
                    "(ORDER BY d) AS r FROM (SELECT id, vec_distance_cosine(emb, embed({q})) AS d FROM hdocs "
                    "ORDER BY d LIMIT 50)) SELECT hdocs.id, coalesce(1.0 / (60 + kw.r), 0) + coalesce(1.0 / "
                    "(60 + mv.r), 0) AS score FROM hdocs LEFT JOIN kw ON kw.id = hdocs.id LEFT JOIN mv ON "
                    "mv.id = hdocs.id WHERE kw.id IS NOT NULL OR mv.id IS NOT NULL ORDER BY score DESC LIMIT 10;")
        secs, res = e.run([template.format(q=sql_text(q)) for q in queries], MEASURE_LIMIT)
        check_ok(res, "hybrid")
        overlaps = []
        for q, vt, got in zip(queries, vec_top, res):
            kw_ids = [rid for (rid,) in ref.execute("SELECT rowid FROM docs_fts WHERE docs_fts MATCH ? ORDER BY rank LIMIT 50", (q,))]
            score = {}
            for rank, rid in enumerate(kw_ids, 1):
                score[rid] = score.get(rid, 0) + 1.0 / (60 + rank)
            for rank, nid in enumerate(vt, 1):
                score[nid + 1] = score.get(nid + 1, 0) + 1.0 / (60 + rank)
            exp = {i for i, _ in sorted(score.items(), key=lambda x: -x[1])[:10]}
            ids = {row[0] for row in got["rows"]}
            overlaps.append(len(ids & exp) / len(exp) if exp else 1.0)
        avg = sum(overlaps) / len(overlaps)
        good = avg >= 0.8
        self.record("hybrid", secs, "ok" if good else "wrong",
                    f"{len(queries)} queries, overlap with the exact result {avg:.2f}" + ("" if good else " < 0.80"))

    def sql_data(self):
        n = self.size["rows"]
        rows = [(i, i % 1000, (i * 7919 % 10007) / 7.0, f"n{i * 31 % 99991}") for i in range(1, n + 1)]
        cats = [(i, f"label{i % 37}") for i in range(1000)]
        tags = [(i, i % 13) for i in range(1, n + 1, 10)]
        return rows, cats, tags

    def group_sql(self):
        names = ["load_rows", "pk_lookup", "index_lookup", "range", "join3", "group_by", "open_query",
                 "pk_lookup_prepared"]
        if not any(self.wanted(x) for x in names):
            return
        S = self.size
        rows, cats, tags = self.sql_data()
        ref = sqlite3.connect(":memory:")
        ref.execute("CREATE TABLE big (id INTEGER PRIMARY KEY, grp INTEGER, val REAL, name TEXT)")
        ref.execute("CREATE TABLE cats (id INTEGER PRIMARY KEY, label TEXT)")
        ref.execute("CREATE TABLE tags (big_id INTEGER, tag INTEGER)")
        ref.executemany("INSERT INTO big VALUES (?, ?, ?, ?)", rows)
        ref.executemany("INSERT INTO cats VALUES (?, ?)", cats)
        ref.executemany("INSERT INTO tags VALUES (?, ?)", tags)
        ref.execute("CREATE INDEX big_name ON big (name)")
        ref.execute("CREATE INDEX big_val ON big (val)")
        ref.execute("CREATE INDEX tags_big ON tags (big_id)")
        r = random.Random(5 + self.seed)
        try:
            e, db = self.engine("sql")
            self.sql_db = db
            _, res = e.run(["CREATE TABLE big (id INTEGER PRIMARY KEY, grp INTEGER, val REAL, name TEXT);",
                            "CREATE TABLE cats (id INTEGER PRIMARY KEY, label TEXT);",
                            "CREATE TABLE tags (big_id INTEGER, tag INTEGER);"], SETUP_LIMIT)
            check_ok(res, "setup")
        except EngineError as ex:
            for name in names:
                if self.wanted(name):
                    self.record(name, None, "error", f"setup: {ex}")
            e.kill()
            return
        try:
            stmts = ["BEGIN;"] if self.transactions else []
            for start in range(0, len(rows), 1000):
                stmts.append("INSERT INTO big VALUES " + ", ".join(
                    f"({a}, {b}, {c!r}, '{d}')" for a, b, c, d in rows[start:start + 1000]) + ";")
            stmts += ["COMMIT;"] if self.transactions else []
            secs, res = e.run(stmts, MEASURE_LIMIT * 3)
            check_ok(res, "load_rows")
            _, chk = e.run(["SELECT count(*), sum(grp) FROM big;"], MEASURE_LIMIT)
            want = list(ref.execute("SELECT count(*), sum(grp) FROM big").fetchone())
            good = chk[0].get("rows") == [want]
            self.record("load_rows", secs, "ok" if good else "wrong",
                        f"{len(rows)} rows" + ("" if self.transactions else " (no transaction: BEGIN not supported yet)"))
            setup = ["INSERT INTO cats VALUES " + ", ".join(f"({a}, '{b}')" for a, b in cats) + ";"]
            for start in range(0, len(tags), 1000):
                setup.append("INSERT INTO tags VALUES " + ", ".join(f"({a}, {b})" for a, b in tags[start:start + 1000]) + ";")
            setup += ["CREATE INDEX big_name ON big (name);", "CREATE INDEX big_val ON big (val);",
                      "CREATE INDEX tags_big ON tags (big_id);"]
            _, res = e.run(setup, SETUP_LIMIT)
            check_ok(res, "setup")
        except EngineError as ex:
            self.record("load_rows", None, "error", str(ex))
            e.close()
            return
        n = len(rows)

        def compare(name, stmts, ordered, limit=MEASURE_LIMIT, detail=""):
            if not self.wanted(name):
                return
            secs, res = e.run(stmts, limit)
            check_ok(res, name)
            wrong = 0
            for sql, got in zip(stmts, res):
                exp = [list(x) for x in ref.execute(sql.rstrip(";")).fetchall()]
                g = got.get("rows", [])
                if not ordered:
                    exp, g = sorted(exp, key=repr), sorted(g, key=repr)
                if not rows_equal(exp, g):
                    wrong += 1
            self.record(name, secs, "ok" if not wrong else "wrong",
                        f"{len(stmts)} queries{detail}" + (f"; {wrong} wrong" if wrong else ""))

        try:
            run_part(self, "pk_lookup", lambda: compare(
                "pk_lookup", [f"SELECT name FROM big WHERE id = {r.randint(1, n)};" for _ in range(S["lookups"])], False))
            run_part(self, "index_lookup", lambda: compare(
                "index_lookup", [f"SELECT id FROM big WHERE name = 'n{r.randint(0, 99990)}';" for _ in range(S["lookups"])],
                False))
            range_stmts = []
            for i in range(S["ranges"]):
                a = r.uniform(0, 1400)
                if i % 2:
                    range_stmts.append(f"SELECT count(*), sum(grp) FROM big WHERE val BETWEEN {a:.3f} AND {a + 5:.3f};")
                else:
                    range_stmts.append(f"SELECT id, val FROM big WHERE val > {a:.3f} ORDER BY val, id LIMIT 10;")
            run_part(self, "range", lambda: compare("range", range_stmts, True))
            join_stmts = []
            for _ in range(S["joins"]):
                a = r.randint(1, max(1, n - 2000))
                join_stmts.append("SELECT cats.label, count(*), sum(tags.tag) FROM big JOIN cats ON big.grp = cats.id "
                                  f"JOIN tags ON tags.big_id = big.id WHERE big.id BETWEEN {a} AND {a + 2000} "
                                  "GROUP BY cats.label ORDER BY cats.label;")
            run_part(self, "join3", lambda: compare("join3", join_stmts, True))
            group_stmts = [f"SELECT grp % {m}, count(*), sum(val), min(name) FROM big GROUP BY grp % {m};"
                           for m in [50, 7, 300, 2, 999][:S["groups"]]]
            run_part(self, "group_by", lambda: compare("group_by", group_stmts, False, detail=f" over {n} rows"))
        finally:
            e.close()

    def group_single(self):
        if not self.wanted("single_inserts"):
            return
        count = self.size["single"]
        try:
            e, _ = self.engine("single")
            _, res = e.run(["CREATE TABLE s (id INTEGER PRIMARY KEY, v TEXT);"], SETUP_LIMIT)
            check_ok(res, "setup")
            secs, res = e.run([f"INSERT INTO s VALUES ({i}, 'value {i}');" for i in range(count)], MEASURE_LIMIT)
            check_ok(res, "single_inserts")
            _, chk = e.run(["SELECT count(*) FROM s;"], MEASURE_LIMIT)
            good = chk[0].get("rows") == [[count]]
            self.record("single_inserts", secs, "ok" if good else "wrong",
                        f"{count} inserts" + ("" if self.file_mode else " (in memory: stage 6 not done yet)"))
            e.close()
        except EngineError as ex:
            self.record("single_inserts", None, "error", str(ex))

    def group_open(self, models):
        for name, needs_model in (("open_query", False), ("open_embed", True)):
            if not self.wanted(name):
                continue
            if not self.file_mode:
                self.record(name, None, "skipped", "needs stage 6 (database files)")
                continue
            if needs_model and not models:
                self.record(name, None, "skipped", "no models (needs stage 7)")
                continue
            if not self.sql_db or not os.path.exists(self.sql_db):
                self.record(name, None, "skipped", "needs the database from the SQL group")
                continue
            stmt = "SELECT embed('a first question');" if needs_model else "SELECT name FROM big WHERE id = 777;"
            times = []
            try:
                for _ in range(self.size["opens"]):
                    t0 = time.perf_counter()
                    p = subprocess.run([self.binary, "--json", self.sql_db], input=stmt.encode(), capture_output=True,
                                       timeout=MEASURE_LIMIT, env=self.env)
                    times.append(time.perf_counter() - t0)
                    line = p.stdout.decode("utf-8", "replace").strip().split("\n")[0]
                    if json.loads(line).get("ok") is not True:
                        raise EngineError(line[:200])
                times.sort()
                self.record(name, times[len(times) // 2], "ok", f"middle of {len(times)} starts")
            except (EngineError, ValueError, subprocess.TimeoutExpired) as ex:
                self.record(name, None, "error", str(ex)[:200])

    def group_prepared(self):
        name = "pk_lookup_prepared"
        if not self.wanted(name):
            return
        if not self.file_mode or not self.sql_db or not os.path.exists(self.sql_db):
            self.record(name, None, "skipped", "needs the database file from the SQL group")
            return
        n = self.size["rows"]
        r = random.Random(11 + self.seed)
        ids = [r.randint(1, n) for _ in range(self.size["lookups"])]
        try:
            e = Engine(self.binary, self.sql_db, self.env, self.work, requests=True)
        except OSError as ex:
            self.record(name, None, "error", str(ex))
            return
        try:
            _, res = e.run([json.dumps({"prepare": "pk", "sql": "SELECT name FROM big WHERE id = ?"})], MEASURE_LIMIT)
            check_ok(res, "prepare")
            stmts = [json.dumps({"run": "pk", "params": [i]}) for i in ids]
            secs, res = e.run(stmts, MEASURE_LIMIT)
            check_ok(res, name)
            wrong = sum(1 for i, got in zip(ids, res) if got.get("rows") != [[f"n{i * 31 % 99991}"]])
            self.record(name, secs, "ok" if not wrong else "wrong",
                        f"{len(ids)} lookups" + (f"; {wrong} wrong" if wrong else ""))
        except EngineError as ex:
            self.record(name, None, "error", str(ex)[:300])
        finally:
            e.close()

    def group_server(self):
        names = ["server_lookup", "server_lookup_1", "server_lookup_8", "server_commit_1", "server_commit_8"]
        if not any(self.wanted(x) for x in names):
            return
        if not self.file_mode:
            for name in names:
                if self.wanted(name):
                    self.record(name, None, "skipped", "needs stage 6 (database files)")
            return
        S = self.size
        n = S["server_rows"]
        db = os.path.join(self.work, "server.db")
        try:
            e = Engine(self.binary, db, self.env, self.work)
            stmts = ["CREATE TABLE kv (id INTEGER PRIMARY KEY, name TEXT);",
                     "CREATE TABLE ins (id INTEGER PRIMARY KEY, client INTEGER, v TEXT);"]
            for start in range(1, n + 1, 1000):
                stmts.append("INSERT INTO kv VALUES " + ", ".join(
                    f"({i}, 'n{i * 31 % 99991}')" for i in range(start, min(n, start + 999) + 1)) + ";")
            _, res = e.run(stmts, SETUP_LIMIT)
            check_ok(res, "setup")
            e.close()
        except EngineError as ex:
            for name in names:
                if self.wanted(name):
                    self.record(name, None, "error", f"setup: {ex}")
            return
        sock_path = db + ".sock"
        err = open(os.path.join(self.work, "server.err"), "wb")
        srv = subprocess.Popen([self.binary, "serve", db], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=err, env=self.env)
        ready = queue.Queue()
        threading.Thread(target=lambda: ready.put(srv.stdout.readline()), daemon=True).start()
        try:
            line = ready.get(timeout=60)
            if not line or json.loads(line).get("ok") is not True:
                raise ValueError(f"no ready line (exit code {srv.poll()})")
        except (queue.Empty, ValueError) as ex:
            srv.kill()
            srv.wait()
            for name in names:
                if self.wanted(name):
                    self.record(name, None, "error", f"./minidb serve: {ex}")
            return
        r = random.Random(13 + self.seed)
        try:
            if self.wanted("server_lookup"):
                try:
                    c = socket.socket(socket.AF_UNIX)
                    c.connect(sock_path)
                    f = c.makefile("rb")
                    c.sendall(b'{"prepare": "pk", "sql": "SELECT name FROM kv WHERE id = ?"}\n')
                    if json.loads(f.readline()).get("ok") is not True:
                        raise EngineError("prepare failed")
                    ids = [r.randint(1, n) for _ in range(S["server_latency"])]
                    times, wrong = [], 0
                    for i in ids:
                        t0 = time.perf_counter()
                        c.sendall(b'{"run": "pk", "params": [%d]}\n' % i)
                        got = f.readline()
                        times.append(time.perf_counter() - t0)
                        if json.loads(got).get("rows") != [[f"n{i * 31 % 99991}"]]:
                            wrong += 1
                    c.close()
                    med = sorted(times)[len(times) // 2]
                    self.record("server_lookup", sum(times), "ok" if not wrong else "wrong",
                                f"{len(ids)} lookups, median {med * 1e6:.0f} us (target 150 us)"
                                + (f"; {wrong} wrong" if wrong else ""))
                except (OSError, ValueError, EngineError) as ex:
                    self.record("server_lookup", None, "error", str(ex)[:200])
            per = S["server_lookups"]
            thr = {}
            for k in (1, 8):
                name = f"server_lookup_{k}"
                if not self.wanted(name):
                    continue
                secs, why = run_clients(sock_path, k, per, n, "lookup", self.seed)
                if secs is None:
                    self.record(name, None, "error", why)
                    continue
                thr[k] = k * per / secs
                extra = ""
                if k == 8 and 1 in thr:
                    extra = (f", {thr[8] / thr[1]:.1f}x one client (target {min(os.cpu_count() or 1, 8) / 2:g}x)")
                self.record(name, secs, "ok" if not why else "wrong", f"{k * per} lookups, {thr[k]:,.0f}/s{extra}"
                            + (f"; {why}" if why else ""))
            per = S["server_commits"]
            thr = {}
            for k in (1, 8):
                name = f"server_commit_{k}"
                if not self.wanted(name):
                    continue
                secs, why = run_clients(sock_path, k, per, n, f"commit{k}", self.seed)
                if secs is None:
                    self.record(name, None, "error", why)
                    continue
                thr[k] = k * per / secs
                extra = ""
                if k == 8 and 1 in thr:
                    extra = f", {thr[8] / thr[1]:.1f}x one client (target 3x)"
                self.record(name, secs, "ok" if not why else "wrong", f"{k * per} commits, {thr[k]:,.0f}/s{extra}"
                            + (f"; {why}" if why else ""))
        finally:
            srv.send_signal(signal.SIGTERM)
            try:
                srv.wait(timeout=30)
            except subprocess.TimeoutExpired:
                srv.kill()
                srv.wait()
            err.close()

    def group_scale(self):
        targets = [("r95", 0.95), ("r99", 0.99), ("exact", 1.0)]
        filters = [("", 0, ""), ("_f10", 3, " WHERE cat < 10"), ("_f1", 2, " WHERE cat = 7"), ("_f01", 4, " WHERE sub = 7")]
        names = ["vec1m_scan", "vec1m_build"] + [f"vec1m_{t}{f}" for t, _ in targets for f, _, _ in filters]
        if not any(self.wanted(x) for x in names):
            return
        S = self.size
        n, m = S["scale_vectors"], S["scale_queries"]
        base = vectors_file("scale", n, 21, 42 + self.seed)
        qfile = vectors_file("scale_queries", 200, 22, 42 + self.seed)
        queries = read_vectors(qfile)[:m]
        try:
            e, _ = self.engine("scale")
            _, r = e.run([f"CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR({DIMS}));",
                          f"INSERT INTO docs (id, cat, sub, emb) SELECT n, n % 100, n % 1000, v "
                          f"FROM read_vectors({sql_text(base)}, {DIMS});"], SETUP_LIMIT * 2)
            check_ok(r, "setup")
        except EngineError as ex:
            for name in names:
                if self.wanted(name):
                    self.record(name, None, "error", f"setup: {ex}")
            e.kill()
            return
        try:
            def search(name, filt, where, need):
                if not self.wanted(name):
                    return
                expected = truth(base, n, qfile, m, 10, filt)
                stmts = [f"SELECT id FROM docs{where} ORDER BY vec_distance_cosine(emb, {vec_literal(q)}) LIMIT 10;"
                         for q in queries]
                secs, res = e.run(stmts, MEASURE_LIMIT * 2)
                check_ok(res, name)
                recalls = [len({row[0] for row in got["rows"]} & set(exp)) / len(exp) if exp else 1.0
                           for exp, got in zip(expected, res)]
                avg = sum(recalls) / len(recalls)
                good = avg >= need - 1e-12
                self.record(name, secs, "ok" if good else ("wrong" if need >= 1.0 else "too inexact"),
                            f"{m} queries, recall {avg:.4f}" + ("" if good else f" < {need}"))

            run_part(self, "vec1m_scan", lambda: search("vec1m_scan", 0, "", 1.0))
            built = []

            def build():
                secs, res = e.run(["CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;"], BUILD_LIMIT * 4)
                check_ok(res, "vec1m_build")
                built.append(True)
                if self.wanted("vec1m_build"):
                    self.record("vec1m_build", secs, "ok", f"{n} vectors")
            if any(self.wanted(x) for x in names[1:]):
                run_part(self, "vec1m_build", build)
            for tname, target in targets:
                todo = [f"vec1m_{tname}{f}" for f, _, _ in filters if self.wanted(f"vec1m_{tname}{f}")]
                if not todo:
                    continue
                if not built:
                    for name in todo:
                        self.record(name, None, "error", "no vector index")
                    continue
                try:
                    _, res = e.run([f"PRAGMA vector_recall = {target};"], MEASURE_LIMIT)
                    check_ok(res, "PRAGMA vector_recall")
                except EngineError as ex:
                    for name in todo:
                        self.record(name, None, "error", str(ex)[:200])
                    continue
                for f, filt, where in filters:
                    name = f"vec1m_{tname}{f}"
                    run_part(self, name, lambda name=name, filt=filt, where=where, target=target:
                             search(name, filt, where, target))
        finally:
            e.close()

    # -- main

    def run(self):
        if not os.path.isfile(self.binary):
            sys.exit(f"{self.binary} not found; build it first (./build.sh)")
        cores = os.cpu_count()
        cpu = cpu_model()
        self.probe()
        models = self.models()
        print(f"minidb benchmarks ({'quick' if self.args.quick else 'full'}, "
              f"{'database file' if self.file_mode else 'in memory'}) on {cores} cores, {cpu}")
        methods = " ".join(f"{k}={v}" for k, v in sorted(self.env.items()) if k.startswith("MINIDB_"))
        if methods:
            print(f"  methods: {methods}")
        t0 = time.time()
        try:
            self.group_vectors()
            self.group_embed(models)
            self.group_keyword(models)
            self.group_sql()
            self.group_single()
            self.group_open(models)
            self.group_prepared()
            self.group_server()
            self.group_scale()
        finally:
            shutil.rmtree(self.work, ignore_errors=True)
        print(f"  ({time.time() - t0:.0f} s in total, including setup)")
        if self.args.csv:
            write_csv(self.args.csv, self.results, self.args.quick, self.file_mode, cores, cpu, methods)
        bad = [r for r in self.results if r[2] not in ("ok", "skipped")]
        return 1 if bad else 0


def client_worker(sock_path, kind, count, n, cid, seed, start, out):
    """One client process of the server benchmarks; puts an error text or '' into out."""
    try:
        c = socket.socket(socket.AF_UNIX)
        c.connect(sock_path)
        f = c.makefile("rb")
        r = random.Random(seed * 1000 + cid)
        if kind == "lookup":
            c.sendall(b'{"prepare": "pk", "sql": "SELECT name FROM kv WHERE id = ?"}\n')
            if json.loads(f.readline()).get("ok") is not True:
                raise RuntimeError("prepare failed")
            ids = [r.randint(1, n) for _ in range(count)]
            start.wait()
            wrong = 0
            for k in range(0, count, 256):
                part = ids[k:k + 256]
                c.sendall(b"".join(b'{"run": "pk", "params": [%d]}\n' % i for i in part))
                for j, i in enumerate(part):
                    line = f.readline()
                    if j == 0 and json.loads(line).get("rows") != [[f"n{i * 31 % 99991}"]]:
                        wrong += 1
            out.put(f"{wrong} wrong answers" if wrong else "")
        else:
            c.sendall(b'{"prepare": "ins", "sql": "INSERT INTO ins (client, v) VALUES (?, ?)"}\n')
            if json.loads(f.readline()).get("ok") is not True:
                raise RuntimeError("prepare failed")
            start.wait()
            bad = 0
            for i in range(count):
                c.sendall(b'{"run": "ins", "params": [%d, "%s-%d"]}\n' % (cid, kind.encode(), i))
                if json.loads(f.readline()).get("changes") != 1:
                    bad += 1
            out.put(f"{bad} inserts failed" if bad else "")
        c.close()
    except Exception as e:  # noqa: BLE001
        out.put(f"client {cid}: {e}"[:200])


def run_clients(sock_path, k, count, n, kind, seed):
    """k client processes; returns (seconds from start to the last answer, error text)."""
    import multiprocessing
    ctx = multiprocessing.get_context("fork")
    start, out = ctx.Event(), ctx.Queue()
    procs = [ctx.Process(target=client_worker, args=(sock_path, kind, count, n, i, seed, start, out))
             for i in range(k)]
    for p in procs:
        p.start()
    time.sleep(0.3)
    t0 = time.perf_counter()
    start.set()
    errors = []
    for _ in procs:
        try:
            errors.append(out.get(timeout=MEASURE_LIMIT * 2))
        except queue.Empty:
            errors.append("timeout")
    secs = time.perf_counter() - t0
    for p in procs:
        p.join(timeout=10)
        if p.is_alive():
            p.kill()
    bad = [e for e in errors if e]
    if any("client" in e or e == "timeout" for e in bad):
        return None, bad[0]
    return secs, "; ".join(bad)


def run_part(bench, name, fn):
    try:
        fn()
    except EngineError as ex:
        bench.record(name, None, "error", str(ex)[:300])


def rows_equal(exp, got):
    if len(exp) != len(got):
        return False
    for er, gr in zip(exp, got):
        if not isinstance(gr, list) or len(er) != len(gr):
            return False
        for a, b in zip(er, gr):
            if isinstance(a, float) or isinstance(b, float):
                if not isinstance(b, (int, float)) or abs(a - b) > 1e-9 * max(1.0, abs(a)):
                    return False
            elif a != b:
                return False
    return True


def cpu_model():
    try:
        with open("/proc/cpuinfo") as f:
            for line in f:
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor() or platform.machine()


def write_csv(path, results, quick, file_mode, cores, cpu, methods):
    try:
        commit = subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"], capture_output=True,
                                text=True).stdout.strip()
    except OSError:
        commit = ""
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    new = not os.path.exists(path)
    with open(path, "a", newline="") as f:
        w = csv.writer(f)
        if new:
            w.writerow(["date", "commit", "cores", "cpu", "size", "storage", "methods", "benchmark", "seconds",
                        "status", "detail"])
        now = time.strftime("%Y-%m-%d %H:%M:%S")
        for name, secs, status, detail in results:
            w.writerow([now, commit, cores, cpu, "quick" if quick else "full", "file" if file_mode else "memory",
                        methods, name, "" if secs is None else f"{secs:.4f}", status, detail])


def main():
    ap = argparse.ArgumentParser(description="Run minidb benchmarks.")
    ap.add_argument("--quick", action="store_true", help="about a tenth of the full sizes")
    ap.add_argument("--only", help="comma-separated benchmark names (see --list); a trailing * matches a prefix")
    ap.add_argument("--skip", help="comma-separated benchmark names to leave out (for example vec1m)")
    ap.add_argument("--csv", help="append the results to this CSV file")
    ap.add_argument("--list", action="store_true", help="list the benchmarks and exit")
    ap.add_argument("--bin", help="program to benchmark (default ./minidb)")
    ap.add_argument("--seed", type=int, default=0, help="data seed (the organizer scores with other seeds)")
    ap.add_argument("--scale", type=float, help=argparse.SUPPRESS)  # for testing bench.py itself
    args = ap.parse_args()
    if args.list:
        for name, kind, desc in BENCHMARKS:
            print(f"{name:<20} {kind:<7} {desc}")
        return 0
    return Bench(args).run()


if __name__ == "__main__":
    sys.exit(main())
