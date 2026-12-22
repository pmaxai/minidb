#!/usr/bin/env python3
"""tests/bench.py with every measured batch of plain queries sent several times, the median of
the times reported (bench.py times each batch once, and one batch of 10-200 queries takes only
milliseconds: too noisy to compare two methods). Batches with writes or embed() are sent once,
as bench.py does (a second time would change the tables, or find the texts in the cache of
recent results).

    BENCH_REPS=7 python3 tools/bench_reps.py [bench.py's arguments]"""
import importlib.util, os, statistics, sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
path = os.path.join(ROOT, "tests", "bench.py")
spec = importlib.util.spec_from_file_location("bench", path)
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)
REPS = int(os.environ.get("BENCH_REPS", "7"))
once = bench.Engine.run


def run(self, statements, limit):
    plain = len(statements) >= 5 and all(
        s.lstrip()[:6].upper() in ("SELECT", "WITH\n", "WITH K", "WITH M") or s.lstrip()[:4].upper() == "WITH"
        for s in statements) and not any("embed(" in s for s in statements)
    if not plain:
        return once(self, statements, limit)
    times = []
    for _ in range(REPS):
        t, res = once(self, statements, limit)
        times.append(t)
    return statistics.median(times), res


bench.Engine.run = run
sys.argv[0] = path
bench.main()
