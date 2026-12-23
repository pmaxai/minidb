#!/usr/bin/env python3
"""Area statements: times batches of waiting statements as tests/bench.py does (all statements of a
batch in one write, one answer line each, json.loads on every line), with the methods serial and
parallel in turn, several batches per engine start, and prints the medians with more digits than
bench.py shows.

    python3 tools/statements_bench.py [--n 1000000] [--reps 9] [--rounds 2] [--bin ./minidb] [--min-us N]
                                      [--only r95,exact_f10,...] [--memory] [--modes A,B] [--interleave]

Needs the bench's data in /tmp/minidb-bench-data (run tests/bench.py once: --only vec1m_scan)."""
import argparse, json, os, queue, statistics, struct, subprocess, sys, tempfile, threading, time

DATA = os.path.join(tempfile.gettempdir(), "minidb-bench-data")
DIMS = 384


def read_vectors(path, count):
    with open(path, "rb") as f:
        data = f.read(count * DIMS * 4)
    return [list(struct.unpack_from(f"<{DIMS}f", data, i * DIMS * 4)) for i in range(len(data) // (DIMS * 4))]


def vec_literal(v):
    return "vector('[" + ",".join("%.9g" % x for x in v) + "]')"


class Engine:
    def __init__(self, binary, dbpath, env):
        self.err = tempfile.TemporaryFile()
        self.p = subprocess.Popen([binary, "--json"] + ([dbpath] if dbpath else []), stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=self.err, env=env)
        self.q = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for raw in self.p.stdout:
            self.q.put(raw)
        self.q.put(None)

    def run(self, statements):
        payload = "".join(s + "\n" for s in statements).encode()

        def write():
            self.p.stdin.write(payload)
            self.p.stdin.flush()
        t0 = time.perf_counter()
        w = threading.Thread(target=write, daemon=True)
        w.start()
        res = []
        while len(res) < len(statements):
            raw = self.q.get(timeout=600)
            if raw is None:
                raise SystemExit("engine stopped")
            res.append(json.loads(raw))
        t = time.perf_counter() - t0
        w.join()
        return t, res

    def close(self):
        self.p.stdin.close()
        self.p.wait()
        self.err.seek(0)
        return self.err.read().decode(errors="replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=1000000)
    ap.add_argument("--reps", type=int, default=9)
    ap.add_argument("--rounds", type=int, default=2)
    ap.add_argument("--bin", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "minidb"))
    ap.add_argument("--min-us")
    ap.add_argument("--only")
    ap.add_argument("--memory", action="store_true")
    ap.add_argument("--modes", default="serial,parallel")
    ap.add_argument("--interleave", action="store_true",
                    help="one program per method at the same time, every batch sent to each in turn (the machine's "
                         "slow moments then fall on both)")
    args = ap.parse_args()
    base = os.path.join(DATA, f"scale_{args.n}x{DIMS}_s42_21.f32")
    queries = read_vectors(os.path.join(DATA, f"scale_queries_200x{DIMS}_s42_22.f32"), 50)
    targets = [("r95", "0.95"), ("r99", "0.99"), ("exact", "1.0")]
    filters = [("", ""), ("_f10", " WHERE cat < 10"), ("_f1", " WHERE cat = 7"), ("_f01", " WHERE sub = 7")]
    only = set(args.only.split(",")) if args.only else None
    times, answers, traces = {}, {}, []
    modes = args.modes.split(",")
    def start(mode, d):
        env = dict(os.environ, MINIDB_STATEMENTS=mode, MINIDB_STATEMENTS_TRACE="1")
        if args.min_us is not None:
            env["MINIDB_STATEMENTS_MIN_US"] = args.min_us
        e = Engine(args.bin, None if args.memory else os.path.join(d, f"{mode}.db"), env)
        _, r = e.run([f"CREATE TABLE docs (id INTEGER, cat INTEGER, sub INTEGER, emb VECTOR({DIMS}));",
                      f"INSERT INTO docs (id, cat, sub, emb) SELECT n, n % 100, n % 1000, v "
                      f"FROM read_vectors('{base}', {DIMS});"])
        assert all(x["ok"] for x in r), r
        return e

    def session(engines):
        """engines: [(mode, Engine)], every batch sent to each of them in turn."""
        def batch(name, where):
            if only and name not in only:
                return
            stmts = [f"SELECT id FROM docs{where} ORDER BY vec_distance_cosine(emb, {vec_literal(q)}) LIMIT 10;"
                     for q in queries]
            for rep in range(args.reps):
                for mode, e in engines if rep % 2 == 0 else engines[::-1]:
                    t, res = e.run(stmts)
                    assert all(x["ok"] for x in res), res[:1]
                    times.setdefault(name, {}).setdefault(mode, []).append(t)
                    got = [[row[0] for row in x["rows"]] for x in res]
                    answers.setdefault(name, {}).setdefault(mode, got)
        batch("scan", "")
        for _, e in engines:
            _, r = e.run(["CREATE VECTOR INDEX docs_emb ON docs (emb) METRIC cosine;"])
            assert r[0]["ok"], r
        for tname, target in targets:
            for _, e in engines:
                e.run([f"PRAGMA vector_recall = {target};"])
            for f, where in filters:
                batch(tname + f, where)
        for mode, e in engines:
            traces.append(mode + ": " + e.close().strip().replace("\n", " | "))

    for rnd in range(args.rounds):
        order = modes if rnd % 2 == 0 else modes[::-1]
        with tempfile.TemporaryDirectory() as d:
            if args.interleave:
                session([(mode, start(mode, d)) for mode in order])
            else:
                for mode in order:
                    session([(mode, start(mode, d))])
    for name, by in times.items():
        line = f"{name:12}"
        med = {}
        for mode in modes:
            ts = sorted(by.get(mode, []))
            if not ts:
                continue
            med[mode] = statistics.median(ts)
            line += f"  {mode} {med[mode] * 1000:7.2f} ms (best {ts[0] * 1000:6.2f})"
        if len(med) == 2:
            line += f"  x{med[modes[0]] / med[modes[1]]:.2f}"
        same = len({json.dumps(a) for a in answers[name].values()}) == 1
        print(line + ("" if same or not name.startswith(("exact", "scan")) else "  ANSWERS DIFFER"))
    for t in traces:
        print(t)


if __name__ == "__main__":
    main()
