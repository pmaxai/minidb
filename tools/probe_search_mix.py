#!/usr/bin/env python3
"""Random statements of a search application: chunks with vectors of documents
with tenants, languages and dates, tags, members, feedback, a keyword index;
nearest chunks with filters and joins, the best chunk per document, mixed and
fused scores, first rows of windows, thresholds, related documents, averages.

Each is asked four times in one process that has the tables in memory, once in
a process of its own on the file, and once with every distance d written
max(d, d), which nothing recognises: all have to agree (recall target 1). Then
the slowest are listed, by the time in memory and in a fresh process with the
recall target of every day (--worst N): those are the forms worth a look.

    python3 tools/probe_search_mix.py [--bin ./minidb] [--seed 1] [--queries 120]
        [--rows 20000] [--dims 32] [--worst 0] [--db FILE (made if it is not there)]
"""
import argparse
import json
import os
import random
import re
import subprocess
import sys
import tempfile
import time

WORDS = "harbor lantern meadow anchor beacon copper falcon quarry ripple summit timber velvet cipher ledger orchid pillar saddle tundra walnut zephyr".split()


def make(binary, db, r, rows, dims):
    docs = rows // 8
    tops = [[r.gauss(0, 1) for _ in range(dims)] for _ in range(max(12, docs // 80))]
    vec = lambda c: "'[%s]'" % ",".join("%.4f" % (x + r.gauss(0, 0.5)) for x in c)
    put = lambda t, xs: ["INSERT INTO %s VALUES %s" % (t, ", ".join(xs[i:i + 500])) for i in range(0, len(xs), 500)]
    common = [r.choice(WORDS[:4] + WORDS) for _ in range(400)]
    s = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, tenant INT NOT NULL, title TEXT, created INT, lang TEXT)",
         "CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc_id INT NOT NULL REFERENCES docs(id), pos INT, body TEXT, v VECTOR(%d), UNIQUE (doc_id, pos))" % dims,
         "CREATE TABLE tags (doc_id INT, tag TEXT, PRIMARY KEY (doc_id, tag)) WITHOUT ROWID", "CREATE TABLE members (user_id INT, tenant INT, PRIMARY KEY (user_id, tenant))",
         "CREATE TABLE queries (id INTEGER PRIMARY KEY, user_id INT, v VECTOR(%d))" % dims, "CREATE TABLE feedback (query_id INT, chunk_id INT, score INT, PRIMARY KEY (query_id, chunk_id))",
         "CREATE INDEX docs_tenant ON docs (tenant)"]
    s += put("docs", ["(%d, %d, 'Doc %d', %d, '%s')" % (i, r.randrange(50), i, 1700000000 + i * 3571, r.choice(["en", "en", "en", "de", "fr"])) for i in range(1, docs + 1)])
    s += put("chunks", ["(%d, %d, %d, '%s', %s)" % (i, (i - 1) // 8 + 1, (i - 1) % 8, " ".join(r.choice(common) for _ in range(r.randint(4, 14))), vec(tops[(i - 1) // 8 // 80 % len(tops)])) for i in range(1, docs * 8 + 1)])
    s += put("tags", ["(%d, 'tag%d')" % (d, t) for d in range(1, docs + 1) for t in range(1, 6) if r.random() < 0.12])
    s += put("members", ["(%d, %d)" % (u, t) for u in range(1, 41) for t in r.sample(range(50), 3)])
    s += put("queries", ["(%d, %d, %s)" % (q, r.randint(1, 40), vec(r.choice(tops))) for q in range(1, 501)])
    s += put("feedback", ["(%d, %d, %d)" % (q, c, r.choice([-1, 1, 1, 2])) for q in range(1, 301) for c in r.sample(range(1, rows), 4)])
    s += ["CREATE VIRTUAL TABLE chunks_fts USING fts5(body, content='chunks', content_rowid='id')", "INSERT INTO chunks_fts(rowid, body) SELECT id, body FROM chunks", "CREATE VECTOR INDEX chunks_v ON chunks (v) METRIC cosine"]
    out = subprocess.run([binary, "--json", db], input=";\n".join(s) + ";\n", capture_output=True, text=True).stdout.splitlines()
    bad = [x for x in out if '"ok": true' not in x[:12]]
    if bad or len(out) != len(s): sys.exit("cannot make the database: %d of %d answers, %s" % (len(out), len(s), bad[:1]))


class Mix:
    def __init__(self, r, vecs, chunks, docs):
        self.r, self.vecs, self.chunks, self.docs = r, vecs, chunks, docs

    def vector(self):
        r = self.r
        if r.random() < 0.3: return "(SELECT v FROM %s WHERE id = %d)" % (r.choice(["queries", "queries", "chunks"]), r.randint(1, len(self.vecs)))
        return "'%s'" % json.dumps([round(x, 4) for x in r.choice(self.vecs)], separators=(",", ":"))

    def filters(self, docs):
        r, f = self.r, []
        if r.random() < 0.35: f.append(r.choice(["c.pos < 3", "c.pos = 0", "c.id <> 77", "length(c.body) > 60", "c.doc_id <> 12", "c.id > %d" % (self.chunks // 3), "c.doc_id BETWEEN 100 AND %d" % (self.docs // 4)]))
        if docs and r.random() < 0.7:
            f.append(r.choice(["d.tenant = %d" % r.randint(0, 49), "d.tenant = %d" % r.randint(0, 49), "d.lang = 'en'", "d.lang <> 'de'", "d.created > %d" % (1700000000 + self.docs * 2000), "d.tenant IN (3, 5, 9)", "d.title LIKE 'Doc 1%'",
                               "d.tenant IN (SELECT tenant FROM members WHERE user_id = %d)" % r.randint(1, 40), "EXISTS (SELECT 1 FROM tags t WHERE t.doc_id = d.id AND t.tag = 'tag1')", "d.id IN (SELECT doc_id FROM tags WHERE tag = 'tag2')"]))
        if not docs and r.random() < 0.45:
            f.append(r.choice(["c.doc_id IN (SELECT id FROM docs WHERE tenant = %d)" % r.randint(0, 49), "EXISTS (SELECT 1 FROM docs d WHERE d.id = c.doc_id AND d.lang = 'fr')", "c.doc_id NOT IN (SELECT doc_id FROM tags WHERE tag = 'tag3')",
                               "(SELECT lang FROM docs d WHERE d.id = c.doc_id) = 'en'", "c.id IN (SELECT rowid FROM chunks_fts WHERE chunks_fts MATCH '%s')" % r.choice(WORDS), "c.id NOT IN (SELECT chunk_id FROM feedback WHERE score < 0)"]))
        return f

    def query(self):
        """A statement with {D} for the distance, and that (None: it has none)."""
        r = self.r
        d = "vec_distance_cosine(c.v, %s)" % self.vector()
        w = r.choice(WORDS)
        m = r.choice([w, w, w + " OR " + r.choice(WORDS), w + " " + r.choice(WORDS), '"%s %s"' % (w, r.choice(WORDS))])
        lim = r.choice([5, 10, 10, 20, 50])
        off = r.choice(["", "", " OFFSET %d" % lim])
        where = lambda f: " WHERE " + " AND ".join(f) if f else ""
        docs = r.random() < 0.6
        item = "chunks c JOIN docs d ON d.id = c.doc_id" if docs else "chunks c"
        form = r.choice(["plain", "plain", "join", "join", "best", "best", "hybrid", "hybrid", "keywords", "fused", "window", "window", "within", "steps", "average", "related", "both"])
        if form == "plain":
            what = r.choice(["c.id", "c.id, c.doc_id, c.pos", "c.id, substr(c.body, 1, 40)", "c.id, round({D}, 5) AS dist", "c.id, (SELECT title FROM docs WHERE id = c.doc_id)", "c.id, (SELECT count(*) FROM chunks x WHERE x.doc_id = c.doc_id)"])
            return "SELECT %s FROM chunks c%s ORDER BY %s, c.id LIMIT %d%s" % (what, where(self.filters(False)), r.choice(["{D}", "{D}", "1 - {D} DESC", "{D} + c.pos * 0.01", "round({D}, 3)"]), lim, off), d
        if form == "join":
            j = r.choice(["chunks c JOIN docs d ON d.id = c.doc_id", "docs d JOIN chunks c ON c.doc_id = d.id", "chunks c LEFT JOIN docs d ON d.id = c.doc_id", "chunks c, docs d"])
            f = self.filters(True) + (["d.id = c.doc_id"] if j == "chunks c, docs d" else [])
            order = r.choice(["{D}", "{D}", "{D} * CASE d.lang WHEN 'en' THEN 0.9 ELSE 1 END", "{D} - d.created * 1e-10"])
            return "SELECT %s FROM %s%s ORDER BY %s, c.id LIMIT %d%s" % (r.choice(["c.id, d.title", "d.title, c.body", "c.id, round({D}, 5) AS s", "d.title, c.pos, 1 - {D} AS score"]), j, where(f), order, lim, off), d
        if form == "best":
            g = r.choice(["d.id", "d.id, d.title", "d.lang", "d.tenant"] if docs else ["c.doc_id", "c.doc_id", "c.pos"])
            more = r.choice(["", "", ", count(*)", ", max(c.pos)", ", avg({D})", ", group_concat(c.pos)"])
            order = r.choice(["best", "best", "min({D}) - 0.01 * count(*)", g.split(",")[0]])
            return "SELECT %s, min({D}) AS best%s FROM %s%s GROUP BY %s%s ORDER BY %s, 1 LIMIT %d%s" % (g.split(",")[0], more, item, where(self.filters(docs)), g, r.choice(["", "", " HAVING min({D}) < 0.7", " HAVING count(*) > 2"]), order, lim, off), d
        found = "chunks_fts JOIN chunks c ON c.id = chunks_fts.rowid" + (" JOIN docs d ON d.id = c.doc_id" if docs else "")
        match = where(["chunks_fts MATCH '%s'" % m] + self.filters(docs))
        if form == "hybrid":
            s, way = r.choice([("bm25(chunks_fts) + 2 * {D}", ""), ("0.7 * (1 - {D}) - 0.3 * bm25(chunks_fts)", " DESC"), ("{D}", ""), ("{D} + rank * 0.1", "")])
            return "SELECT c.id%s, round(%s, 6) AS s FROM %s%s ORDER BY %s%s, c.id LIMIT %d%s" % (", d.title" if docs else "", s, found, match, s, way, lim, off), d
        if form == "keywords":
            if r.random() < 0.5: return "SELECT c.id, snippet(chunks_fts, 0, '[', ']', '…', 8) FROM %s%s ORDER BY %s, c.id LIMIT %d%s" % (found, match, r.choice(["rank", "bm25(chunks_fts)", "c.pos, rank"]), lim, off), None
            g = r.choice(["d.id", "d.tenant", "c.doc_id"] if docs else ["c.doc_id", "c.doc_id", "c.pos"])
            best, down = r.choice([("min(rank)", ""), ("min(bm25(chunks_fts))", ""), ("max(-bm25(chunks_fts))", " DESC"), ("min(rank)", " DESC"), ("sum(rank)", "")])
            more = r.choice(["", ", count(*)", ", count(*)", ", max(c.pos), min(c.id)"] + ([", d.title"] if g == "d.id" else []))
            having = r.choice(["", "", "", " HAVING count(*) > 1", " HAVING min(rank) < -0.5"])
            return "SELECT %s, round(%s, 6) AS best%s FROM %s%s GROUP BY %s%s ORDER BY %s%s, 1 LIMIT %d%s" % (g, best, more, found, match, g, having, best, down, lim, off), None
        if form == "fused":
            k = r.choice([20, 50, 100])
            a = "WITH a AS (SELECT c.id, row_number() OVER (ORDER BY {D}, c.id) AS n FROM chunks c%s ORDER BY {D}, c.id LIMIT %d), b AS (SELECT rowid AS id, row_number() OVER (ORDER BY rank, rowid) AS n FROM chunks_fts WHERE chunks_fts MATCH '%s' ORDER BY rank, rowid LIMIT %d) " % (
                where(self.filters(False)), k, m, k)
            return a + r.choice(["SELECT coalesce(a.id, b.id) AS i, coalesce(1.0/(60+a.n),0)+coalesce(1.0/(60+b.n),0) AS s FROM a FULL JOIN b ON a.id = b.id ORDER BY s DESC, i LIMIT %d" % lim,
                                 "SELECT x.id, sum(1.0/(60+x.n)) AS s, d.title FROM (SELECT * FROM a UNION ALL SELECT * FROM b) x JOIN chunks c2 ON c2.id = x.id JOIN docs d ON d.id = c2.doc_id GROUP BY x.id ORDER BY s DESC, x.id LIMIT %d" % lim]), d
        if form == "window":
            g = r.choice(["d.tenant", "d.lang"] if docs else ["c.doc_id", "c.doc_id", "c.pos"])
            return "SELECT * FROM (SELECT c.id, %s AS g, {D} AS dist, row_number() OVER (PARTITION BY %s ORDER BY {D}, c.id) AS rn FROM %s%s) WHERE rn <= %d ORDER BY %s LIMIT %d" % (
                g, g, item, where(self.filters(docs)), r.choice([1, 2, 3]), r.choice(["dist, id", "g, rn", "g, rn"]), lim), d
        if form == "within":
            what, tail = r.choice([("count(*)", ""), ("count(DISTINCT c.doc_id)", ""), ("c.doc_id, count(*)", " GROUP BY 1 ORDER BY 1"), ("c.id, {D}", " ORDER BY c.id")])
            return "SELECT %s FROM %s%s%s" % (what, item, where(["{D} < %g" % r.choice([0.1, 0.2, 0.4, 0.8])] + self.filters(docs)), tail), d
        if form == "steps":
            return "WITH hits AS (SELECT c.id, c.doc_id, {D} AS dist FROM chunks c%s ORDER BY dist, c.id LIMIT %d) %s" % (where(self.filters(False)), r.choice([20, 50, 200]), r.choice([
                "SELECT h.*, d.title FROM hits h JOIN docs d ON d.id = h.doc_id WHERE d.lang = 'en' ORDER BY h.dist, h.id LIMIT 10", "SELECT doc_id, min(dist), count(*) FROM hits GROUP BY doc_id ORDER BY 2, 1 LIMIT 10",
                "SELECT h.id, group_concat(n.pos) FROM hits h JOIN chunks n ON n.doc_id = h.doc_id GROUP BY h.id ORDER BY h.dist, h.id LIMIT 5", "SELECT d.lang, count(*), avg(dist) FROM hits h JOIN docs d ON d.id = h.doc_id GROUP BY d.lang ORDER BY 1"])), d
        if form == "average":
            g = r.choice(["d.lang", "d.tenant"]) if docs else "c.pos"
            return "SELECT %s, avg({D}), min({D}), count(*) FROM %s%s GROUP BY 1 ORDER BY %s, 1 LIMIT 20" % (g, item, where(self.filters(docs)), r.choice(["1", "2", "3"])), d
        if form == "related":
            k = r.randint(1, self.chunks)
            near = lambda x, y: "vec_distance_cosine(%s.v, %s.v)" % (x, y)
            return r.choice(["SELECT b.id, %s AS dist FROM chunks a JOIN chunks b ON b.doc_id <> a.doc_id WHERE a.id = %d ORDER BY dist, b.id LIMIT %d" % (near("a", "b"), k, lim),
                             "SELECT b.doc_id, min(%s) AS dist FROM chunks a JOIN chunks b ON b.doc_id <> a.doc_id WHERE a.doc_id = %d GROUP BY b.doc_id ORDER BY dist, 1 LIMIT %d" % (near("a", "b"), k // 8 + 1, lim),
                             "SELECT a.id, (SELECT b.id FROM chunks b WHERE b.doc_id <> a.doc_id ORDER BY %s, b.id LIMIT 1) FROM chunks a WHERE a.doc_id = %d ORDER BY a.id" % (near("a", "b"), k // 8 + 1),
                             "SELECT d2.title, min(%s) AS dist FROM chunks a, chunks b JOIN docs d2 ON d2.id = b.doc_id WHERE a.doc_id = %d AND b.doc_id <> a.doc_id AND %s GROUP BY d2.id ORDER BY dist, d2.id LIMIT %d" % (
                                 near("a", "b"), k // 8 + 1, r.choice(["d2.lang = 'en'", "d2.tenant = %d" % r.randrange(50), "d2.created > 0"]), lim)]), None
        return "SELECT * FROM (SELECT c.id, 'v' AS src, {D} AS s FROM chunks c%s ORDER BY s, c.id LIMIT %d) UNION ALL SELECT * FROM (SELECT rowid, 'k', rank FROM chunks_fts WHERE chunks_fts MATCH '%s' ORDER BY rank, rowid LIMIT %d)" % (where(self.filters(False)), lim, m, lim), d


def same(a, b):
    if a["ok"] != b["ok"]: return False
    if not a["ok"]: return True
    row = lambda x: [round(v, 5) if isinstance(v, float) else v for v in x]
    x, y = [row(v) for v in a["rows"]], [row(v) for v in b["rows"]]
    near = lambda u, v: u == v or (isinstance(u, float) and isinstance(v, float) and abs(u - v) < 3e-5)
    return len(x) == len(y) and all(len(u) == len(v) and all(map(near, u, v)) for u, v in zip(x, y))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--queries", type=int, default=120)
    ap.add_argument("--rows", type=int, default=20000)
    ap.add_argument("--dims", type=int, default=32)
    ap.add_argument("--worst", type=int, default=0)
    ap.add_argument("--db")
    a = ap.parse_args()
    r = random.Random(a.seed)
    with tempfile.TemporaryDirectory() as tmp:
        db = a.db or os.path.join(tmp, "mix.db")
        if not os.path.exists(db): make(a.bin, db, r, a.rows, a.dims)
        start = lambda: subprocess.Popen([a.bin, "--json", db], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

        def ask(p, q):
            t = time.perf_counter()
            p.stdin.write(q + ";\n")
            p.stdin.flush()
            line = p.stdout.readline()
            return json.loads(line) if line else {"ok": False, "error": "no answer"}, (time.perf_counter() - t) * 1000

        plain, warm = start(), start()
        for p in (plain, warm):
            ask(p, "PRAGMA vector_recall = 1")
            ask(p, "SELECT row_number() OVER (ORDER BY id), body, v FROM chunks ORDER BY id LIMIT 1")
        vecs = [json.loads(v) for v, in ask(plain, "SELECT CAST(v AS TEXT) FROM queries LIMIT 200")[0]["rows"]]
        chunks, docs = [ask(plain, "SELECT count(*) FROM " + t)[0]["rows"][0][0] for t in ("chunks", "docs")]
        mix = Mix(r, vecs, chunks, docs)
        wrong = failed = 0
        times = []
        for _ in range(a.queries):
            q, d = mix.query()
            s = q.replace("{D}", d) if d else q
            runs = [ask(warm, s) for _ in range(4)]
            fresh = start()
            ask(fresh, "PRAGMA vector_recall = 1")
            cold = ask(fresh, s)[0]
            fresh.stdin.close()
            fresh.wait()
            truth = ask(plain, q.replace("{D}", "max(%s, %s)" % (d, d)))[0] if d else runs[0][0]
            failed += not truth["ok"]
            if a.worst:
                ask(warm, "PRAGMA vector_recall = 0.95")
                hot_ms = min(ask(warm, s)[1] for _ in range(3))
                ask(warm, "PRAGMA vector_recall = 1")
                fresh = start()
                ask(fresh, "SELECT 1")
                times.append((hot_ms, ask(fresh, s)[1], s))
                fresh.stdin.close()
                fresh.wait()
            for name, got in (("in memory", runs[0][0]), ("again", runs[3][0]), ("fresh process", cold)):
                if same(got, truth): continue
                wrong += 1
                if wrong <= 5: print("WRONG (%s) %s\n  got  %s\n  want %s" % (name, s[:900], str(got.get("rows", got))[:300], str(truth.get("rows", truth))[:300]))
        for p in (plain, warm):
            p.stdin.close()
            p.wait()
    short = lambda s: re.sub(r"'\[[^']*\]'", "'…'", s)[:300]
    if a.worst:
        print("ms in memory | in a fresh process")
        for t, c, s in sorted(times, reverse=True)[:a.worst]: print("%8.2f %8.2f  %s" % (t, c, short(s)))
        print("ms in a fresh process | in memory")
        for t, c, s in sorted(times, key=lambda x: -x[1])[:a.worst]: print("%8.2f %8.2f  %s" % (c, t, short(s)))
    print("%d queries, %d fail, %d wrong" % (a.queries, failed, wrong))
    return 1 if wrong or failed else 0


if __name__ == "__main__":
    sys.exit(main())
