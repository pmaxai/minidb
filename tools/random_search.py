#!/usr/bin/env python3
"""random_search.py [--bin B]... [--seed S] [--queries N] [--no-index] [--slow MS]: random retrieval
statements as programs over documents write them (nearest rows, distances with min/avg/count, keyword
hits, both together; with joins, lists, EXISTS, windows and rows of a query table around them) over
12,000 documents in 96,000 chunks. Prints the slowest, and with two programs also those whose answers
differ and those that got slower. The times are the best of three runs. For finding what to speed up
next: probe_*.py look for wrong answers."""
import argparse, math, os, random, subprocess, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORDS = ("ledger harbor signal copper meadow lantern orbit thread granite willow cipher anchor velvet summit "
         "ember quarry ripple falcon timber beacon").split()
LOAD = [
    "CREATE TABLE docs (id INTEGER PRIMARY KEY, tenant INT NOT NULL, title TEXT, created INT, lang TEXT)",
    "CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc_id INT NOT NULL REFERENCES docs(id), pos INT, body TEXT, v VECTOR(64), UNIQUE (doc_id, pos))",
    "CREATE TABLE tags (doc_id INT, tag TEXT, PRIMARY KEY (doc_id, tag)) WITHOUT ROWID",
    "CREATE TABLE members (user_id INT, tenant INT, role TEXT, PRIMARY KEY (user_id, tenant))",
    "CREATE TABLE queries (id INTEGER PRIMARY KEY, user_id INT, v VECTOR(64), at INT)",
    "CREATE TABLE feedback (query_id INT, chunk_id INT, score INT, PRIMARY KEY (query_id, chunk_id))",
    "CREATE TABLE words (n INT PRIMARY KEY, w TEXT)",
    "INSERT INTO words VALUES " + ", ".join("(%d, '%s')" % (i, w) for i, w in enumerate(WORDS)),
    "INSERT INTO docs WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 12000) SELECT x, x * 7919 % 50, "
    "'Doc ' || x, 1700000000 + x * 3571 % 9000000, CASE x % 5 WHEN 0 THEN 'de' WHEN 1 THEN 'fr' ELSE 'en' END FROM c",
    "INSERT INTO chunks WITH RECURSIVE c(x) AS (SELECT 0 UNION ALL SELECT x + 1 FROM c WHERE x < 95999), s(i) AS (SELECT 1 UNION ALL "
    "SELECT i + 1 FROM s WHERE i < 64) SELECT x + 1, x / 8 + 1, x % 8, 'chunk ' || x || ' about topic ' || (x / 8 % 97) || ' ' || "
    "(SELECT w FROM words WHERE n = x * 7 % 20) || ' ' || (SELECT w FROM words WHERE n = x / 20 * 11 % 20) || ' ' || (SELECT w FROM words WHERE n = x / 400 % 20), "
    "(SELECT '[' || group_concat(round(sin(x / 8 % 300 * i * 1.7) + 0.6 * sin(x * i * 0.37), 4), ',') || ']' FROM s) FROM c",
    "INSERT INTO tags SELECT id, 'tag' || (id % 40) FROM docs UNION SELECT id, 'tag' || (id * 13 % 200) FROM docs",
    "INSERT INTO members WITH RECURSIVE c(x) AS (SELECT 0 UNION ALL SELECT x + 1 FROM c WHERE x < 1499) SELECT x / 3 + 1, (x * 17 + x / 50) % 50, "
    "CASE x % 3 WHEN 0 THEN 'admin' ELSE 'user' END FROM c WHERE 1 ON CONFLICT DO NOTHING",
    "INSERT INTO queries SELECT id, id % 500 + 1, (SELECT v FROM chunks c WHERE c.id = d.id * 7), 1709000000 + id FROM docs d WHERE id <= 2000",
    "INSERT INTO feedback SELECT q.id, (q.id * 37 + d.id * 11) % 96000 + 1, d.id % 5 FROM queries q, docs d WHERE d.id <= 10",
    "CREATE VIRTUAL TABLE chunks_fts USING fts5(body, content='chunks', content_rowid='id')",
    "INSERT INTO chunks_fts(chunks_fts) VALUES ('rebuild')",
]


class Maker:
    def __init__(self, r):
        self.r = r

    def pick(self, *of):
        return self.r.choice(of)

    def around(self, a, b):
        """a: from the row of queries around this one; b: a constant."""
        return a if self.outer and self.r.random() < 0.5 else str(b)

    def match(self):
        r, two = self.r, self.r.sample(WORDS, 2)
        return "'%s'" % self.pick(two[0], two[0] + " " + two[1], two[0] + " OR " + two[1], '"topic %d"' % r.randint(1, 96), two[0] + " NOT " + two[1], two[0][:3] + "*")

    def tables(self):
        r, frm, conds = self.r, ["chunks c"], []
        if self.keyword:
            frm = self.pick(["chunks_fts", "JOIN chunks c ON c.id = chunks_fts.rowid"], ["chunks c", "JOIN chunks_fts ON chunks_fts.rowid = c.id"])
            conds.append("chunks_fts MATCH " + self.match())
        if r.random() < 0.6:
            frm.append("JOIN docs d ON d.id = c.doc_id")
            if r.random() < 0.8:
                conds.append(self.pick("d.lang = 'en'", "d.tenant = " + self.around("q.user_id % 50", r.randint(0, 49)), "d.created > %d" % (1700000000 + r.randint(0, 9000000)),
                                       "d.id = " + self.around("q.id", r.randint(1, 12000)), "d.id < %d" % self.pick(50, 3000), "d.title LIKE 'Doc 1%'", "d.tenant IN (1, 2, 3)",
                                       "d.title = 'Doc %d'" % r.randint(1, 12000)))
            if r.random() < 0.3:
                frm.append("JOIN members m ON m.tenant = d.tenant")
                conds.append("m.user_id = " + self.around("q.user_id", r.randint(1, 500)))
        if r.random() < 0.2:
            frm.append("JOIN tags t ON t.doc_id = c.doc_id")
            conds.append(self.pick("t.tag = 'tag%d'" % r.randint(0, 199), "t.tag IN ('tag1', 'tag2')"))
        if r.random() < 0.25:
            frm.append(self.pick("JOIN", "JOIN", "LEFT JOIN") + " feedback f ON f.chunk_id = c.id")
            conds.append(self.pick("f.score > 2", "f.query_id = " + self.around("q.id", r.randint(1, 2000)), "f.score IS NOT NULL"))
        for _ in range(self.pick(0, 0, 1, 1, 2)):
            conds.append(self.pick(
                "c.pos = 0", "c.pos < 4", "c.doc_id = " + self.around("q.id", r.randint(1, 12000)), "c.body LIKE '%%topic %d%%'" % r.randint(1, 96),
                "c.id IN (SELECT f2.chunk_id FROM feedback f2 WHERE f2.query_id = %s)" % self.around("q.id", r.randint(1, 2000)),
                "c.id NOT IN (SELECT f2.chunk_id FROM feedback f2 WHERE f2.score = %d)" % r.randint(0, 4),
                "c.id IN (SELECT rowid FROM chunks_fts WHERE chunks_fts MATCH %s)" % self.match(),
                "EXISTS (SELECT 1 FROM tags t2 WHERE t2.doc_id = c.doc_id AND t2.tag = 'tag%d')" % r.randint(0, 199),
                "NOT EXISTS (SELECT 1 FROM feedback f3 WHERE f3.chunk_id = c.id AND f3.query_id = %s)" % self.around("q.id", r.randint(1, 2000)),
                "%s < %s" % (self.dist, self.pick("0.1", "0.3", "0.6", "0.9")), "c.id <> %d" % r.randint(1, 96000),
                "c.doc_id IN (SELECT d2.id FROM docs d2 WHERE d2.tenant = %s)" % self.around("q.user_id % 50", r.randint(0, 49)), "length(c.body) > 24"))
        return " ".join(frm), conds

    def score(self):
        """What the rows are sorted by, the smallest first."""
        if not self.keyword or self.r.random() < 0.3: return self.dist
        return self.pick("bm25(chunks_fts)", "chunks_fts.rank", "0.7 * %s + 0.02 * bm25(chunks_fts)" % self.dist)

    def both(self):
        """Keyword hits and nearest rows as one ranking."""
        k, more = self.pick(20, 100), self.pick("", " JOIN docs d ON d.id = s.id / 8 + 1 WHERE d.lang = 'en'")
        near = "SELECT id, row_number() OVER (ORDER BY %s) AS r FROM chunks c ORDER BY r LIMIT %d" % (self.dist, k)
        hits = "SELECT rowid AS id, row_number() OVER (ORDER BY rank) AS r FROM chunks_fts WHERE chunks_fts MATCH %s ORDER BY r LIMIT %d" % (self.match(), k)
        if self.r.random() < 0.5:
            return ("WITH near AS (%s), hits AS (%s), s AS (SELECT id, sum(1.0 / (60 + r)) AS score FROM (SELECT * FROM near UNION ALL SELECT * FROM hits) GROUP BY id) "
                    "SELECT s.id, s.score FROM s%s ORDER BY s.score DESC, s.id LIMIT 10" % (near, hits, more))
        return ("WITH near AS (%s), hits AS (%s) SELECT coalesce(near.id, hits.id) AS id, coalesce(1.0 / (60 + near.r), 0) + coalesce(1.0 / (60 + hits.r), 0) AS score "
                "FROM near FULL JOIN hits ON hits.id = near.id ORDER BY score DESC, 1 LIMIT 10" % (near, hits))

    def statement(self):
        r = self.r
        self.outer, self.keyword = r.random() < 0.35, r.random() < 0.3
        self.dist = "vec_distance_cosine(c.v, %s)" % ("q.v" if self.outer else "(SELECT v FROM queries WHERE id = %d)" % r.randint(1, 2000))
        if not self.outer and r.random() < 0.08: return self.both()
        frm, conds = self.tables()
        by, k, kind = self.score(), self.pick(1, 3, 10, 10, 50), r.random()
        at = lambda *more: frm + (" WHERE " + " AND ".join(conds + list(more)) if conds or more else "")
        if self.outer and r.random() < 0.3:
            return "SELECT q.id FROM queries q WHERE q.id <= %d AND EXISTS (SELECT 1 FROM %s)" % (self.pick(20, 100), at(self.dist + " < 0.3"))
        if kind < 0.4: s = "SELECT %s FROM %s ORDER BY %s LIMIT %d" % ("c.id" if self.outer else self.pick("c.id", "c.id, c.body", "c.id, " + by), at(), by, 1 if self.outer else k)
        elif kind < 0.55: s = "SELECT min(%s) FROM %s" % (self.dist, at())
        elif kind < 0.65: s = "SELECT count(*) FROM %s" % at(*([] if self.keyword and r.random() < 0.5 else ["%s < %s" % (self.dist, self.pick("0.2", "0.5"))]))
        elif self.outer: s = "SELECT avg(%s) FROM %s" % (self.dist, at())
        elif kind < 0.88: s = "SELECT c.doc_id, %s(%s) AS best FROM %s GROUP BY c.doc_id ORDER BY best LIMIT %d" % ("min" if kind < 0.8 else "avg", self.dist, at(), k)
        else: s = "SELECT id FROM (SELECT c.id AS id, row_number() OVER (PARTITION BY c.doc_id ORDER BY %s) AS rn FROM %s) WHERE rn = 1 ORDER BY id LIMIT 10" % (self.dist, at())
        return "SELECT q.id, (%s) FROM queries q WHERE q.id <= %d" % (s, self.pick(20, 20, 100)) if self.outer else s


def start(program, load):
    p = subprocess.Popen([program, "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
    for s in load:
        p.stdin.write(s + ";\n")
        p.stdin.flush()
        got = p.stdout.readline()
        if not got.startswith('{"ok": true'): raise SystemExit("%s: %s" % (s[:80], got[:200]))
    return p


def times(program, load, queries, limit):
    """[(ms, answer)]; a statement that takes longer than limit seconds is stopped."""
    out, p = [], start(program, load)
    for q in queries:
        best, line, timer = 1e9, "", threading.Timer(limit, p.kill)
        timer.start()
        try:
            for _ in range(3):
                t = time.perf_counter()
                p.stdin.write(q + ";\n")
                p.stdin.flush()
                line = p.stdout.readline()
                if not line: raise OSError
                best = min(best, (time.perf_counter() - t) * 1000)
        except OSError:
            best, line = limit * 1000.0, "stopped after %d s or crashed" % limit
            p.wait()
            p = start(program, load)
        timer.cancel()
        out.append((best, line))
    p.stdin.close()
    p.wait()
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", action="append")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--queries", type=int, default=200)
    ap.add_argument("--no-index", action="store_true", help="no vector index")
    ap.add_argument("--show", type=int, default=12)
    ap.add_argument("--limit", type=int, default=12, help="seconds after which a statement is stopped")
    a = ap.parse_args()
    maker = Maker(random.Random(a.seed))
    queries = [maker.statement() for _ in range(a.queries)]
    load = LOAD + ([] if a.no_index else ["CREATE VECTOR INDEX chunks_v ON chunks (v) METRIC cosine"])
    bins = [os.path.abspath(b) for b in a.bin or [os.path.join(ROOT, "minidb")]]
    got = [times(b, load, queries, a.limit) for b in bins]
    row = lambda i: " ".join("%9.2f" % g[i][0] for g in got) + "  " + queries[i]
    every = range(len(queries))
    if len(got) > 1:
        differ = [i for i in every if got[0][i][1] != got[1][i][1]]
        print("%d answers differ" % len(differ))
        for i in differ[:6]: print("  %s\n    %s\n    %s" % (queries[i], got[0][i][1][:300].strip(), got[1][i][1][:300].strip()))
        more = [(got[0][i][0] + 0.05) / (got[1][i][0] + 0.05) for i in every]
        print("time beside the other program: geometric mean %.3f, all %.0f and %.0f ms, %d faster and %d slower by a quarter" % (
            math.exp(sum(map(math.log, more)) / len(more)), *(sum(g[i][0] for i in every) for g in got[:2]), sum(m < 0.8 for m in more), sum(m > 1.25 for m in more)))
        print("ms, slower than the other program:")
        for i in sorted(every, key=lambda i: -got[0][i][0] / max(got[1][i][0], 0.3))[:a.show]: print(row(i))
    failed = [i for i in every if not got[0][i][1].startswith('{"ok": true')]
    print("%d queries, %d with an error; all %.0f ms; ms, the slowest:" % (len(queries), len(failed), sum(g[0] for g in got[0])))
    for i in failed[:4]: print("  %s\n    %s" % (queries[i], got[0][i][1][:200].strip()))
    for i in sorted(every, key=lambda i: -got[0][i][0])[:a.show]: print(row(i))


if __name__ == "__main__":
    main()
