#!/usr/bin/env python3
"""WITH tables joined to others, against sqlite3, the order of rows included.

How many rows SQLite expects of a WITH table decides which table of a join
leads: of a recursive one as many as a step gives (cte.c `rows_expected`), of one
that another FROM item had made for it a number that knows nothing of it
(Source.again). Small random trees and lists with random indexes; walks up and down
them, and WITH tables with LIMIT, DISTINCT, GROUP BY or a set operation, joined
once or twice to the tables, to themselves and to a third table, also read in
subqueries.

  tools/probe_cte_order.py [--bin ./minidb] [--rounds N] [--seed N]
"""
import argparse
import json
import os
import random
import sqlite3
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INDEXES = ["tree(parent)", "tree(name)", "tree(k, parent)", "d(tid)", "d(v)", "d(s, tid)"]


def tables(r):
    n = r.choice([8, 30, 30, 120])
    ids = r.sample(range(1, n + 1), n)
    sql = ["CREATE TABLE tree(id INTEGER PRIMARY KEY, parent INT, name TEXT, k INT)",
           "INSERT INTO tree(id, parent, name, k) VALUES " + ", ".join(
               f"({i}, {'NULL' if i < 3 else r.randrange(1, i)}, 'n{r.randrange(40)}', {r.randrange(9)})" for i in ids),
           "CREATE TABLE d(tid INT, v INT, s TEXT)",
           "INSERT INTO d VALUES " + ", ".join(f"({r.randrange(1, n + 4)}, {r.randrange(9)}, 's{r.randrange(5)}')" for _ in range(r.choice([5, 40])))]
    return n, sql + [f"CREATE INDEX i{i} ON {k}" for i, k in enumerate(r.sample(INDEXES, r.choice([0, 1, 2, 3])))]


def equal(r, a, b):
    return r.choice([f"{a} = {b}", f"{b} = {a}"])


def recursive(r, n):
    down = r.random() < 0.7
    end = r.choice(["", "", "", "", "", " LIMIT 3", " LIMIT 20", " LIMIT 20 OFFSET 2", " ORDER BY 2 DESC", " ORDER BY 1"])
    start = r.choice([f"SELECT {r.randrange(1, n)}, 0", "SELECT id, 0 FROM tree WHERE parent IS NULL", f"SELECT id, 0 FROM tree WHERE id = {r.randrange(1, n)}",
                      f"SELECT id, 0 FROM tree WHERE k = {r.randrange(9)}"])
    on = equal(r, *(("t.parent", "c.id") if down else ("t.id", "c.id")))
    where = [on] if (comma := r.random() < 0.2) else []
    where += ["c.d < 3"] if r.random() < 0.3 else []
    where += [] if down else ["t.parent IS NOT NULL"]
    source = r.choice(["tree t, c", "c, tree t"]) if comma else r.choice([f"tree t JOIN c ON {on}", f"c JOIN tree t ON {on}"])
    step = f"SELECT {'t.id' if down else 't.parent'}, c.d + 1 FROM {source}{' WHERE ' if where else ''}{' AND '.join(where)}"
    if r.random() < 0.15 and down:
        step += " UNION ALL SELECT c.id - 1, c.d + 1 FROM c WHERE c.id > 0 AND c.d < 2"
    return f"WITH RECURSIVE c(id, d) AS ({start} {'UNION ALL' if 'UNION ALL' in step else r.choice(['UNION ALL', 'UNION'])} {step}{end})"


def plain(r, n):
    how = r.choice(["", "", " MATERIALIZED"])
    body = r.choice([f"SELECT id, k FROM tree ORDER BY id DESC LIMIT {r.randrange(1, 40)}", "SELECT DISTINCT parent, k FROM tree", "SELECT k, count(*) FROM tree GROUP BY k",
                     "SELECT tid, max(v) FROM d GROUP BY tid", "SELECT id, k FROM tree UNION SELECT tid, v FROM d", f"SELECT id, k FROM tree WHERE k < {r.randrange(9)} UNION ALL SELECT tid, v FROM d",
                     "SELECT t.id, d.v FROM tree t JOIN d ON d.tid = t.id", "SELECT parent, k FROM tree WHERE k = 3 LIMIT 5"])
    return f"WITH c(id, d) AS{how} ({body})"


def query(r, n):
    with_ = (recursive if r.random() < 0.6 else plain)(r, n)
    e = lambda a, b: equal(r, a, b)
    kind = r.random()
    limit = r.choice(["", "", "", " LIMIT 5"])
    if kind < 0.08:
        return f"{with_} SELECT x.id, count(*) FROM c JOIN tree x ON {e('x.parent', 'c.id')} GROUP BY x.name{limit}"
    if kind < 0.16:
        return f"{with_} SELECT * FROM tree x WHERE x.id IN (SELECT id FROM c){limit}"
    if kind < 0.24:
        return f"{with_} SELECT c.d, x.* FROM tree x JOIN c ON {e('x.id', 'c.id')} WHERE (SELECT count(*) FROM c) > {r.randrange(4)}{limit}"
    if kind < 0.3:
        return f"{with_} SELECT y.n, c.d, x.* FROM (SELECT count(*) AS n FROM c) y JOIN c ON y.n > c.d JOIN tree x ON {e('x.k', 'c.d')}{limit}"
    frm, shown = r.choice([
        (f"c JOIN tree x ON {e('x.id', 'c.id')}", "c.d, x.*"), (f"tree x JOIN c ON {e('x.id', 'c.id')}", "c.d, x.*"), (f"c LEFT JOIN tree x ON {e('x.parent', 'c.id')}", "c.*, x.*"),
        (f"tree x LEFT JOIN c ON {e('x.id', 'c.id')}", "c.*, x.*"), (f"c JOIN d x ON {e('x.tid', 'c.id')}", "c.d, x.*"), (f"d x JOIN c ON {e('x.tid', 'c.id')}", "c.d, x.*"),
        (f"c JOIN tree x ON {e('x.id', 'c.id')} JOIN d y ON {e('y.tid', 'x.id')}", "c.d, x.*, y.*"), (f"c JOIN tree x ON {e('x.id', 'c.id')} LEFT JOIN d y ON {e('y.tid', 'c.id')}", "c.d, x.*, y.*"),
        (f"d y JOIN tree x ON {e('x.id', 'y.tid')} JOIN c ON {e('c.id', 'x.parent')}", "c.d, x.*"), ("c x", "x.*"), ("c CROSS JOIN tree x ON x.id = c.id", "c.d, x.*"),
        (f"c x JOIN c ON {e('x.id', 'c.id')}", "c.*, x.*"), (f"c JOIN c x ON {e('x.d', 'c.d')}", "c.*, x.*"), (f"c x JOIN c ON {e('x.id', 'c.id')} JOIN tree t ON {e('t.id', 'c.d')}", "c.*, x.*, t.name")])
    where = r.choice(["", "", "", " WHERE x.d > 1" if "c x" in frm else f" WHERE x.id > {r.randrange(n)}" if "tree x" in frm else " WHERE x.v > 3", " WHERE c.d > 0" if frm != "c x" else ""])
    return f"{with_} SELECT {shown} FROM {frm}{where}{limit}"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    p.add_argument("--rounds", type=int, default=60)
    p.add_argument("--queries", type=int, default=20)
    p.add_argument("--seed", type=int, default=1)
    a = p.parse_args()
    total = differ = 0
    for seed in range(a.seed, a.seed + a.rounds):
        r = random.Random(seed)
        n, load = tables(r)
        queries = [query(r, n) for _ in range(a.queries)]
        out = subprocess.run([a.bin, "--json"], input=";\n".join(load + queries) + ";\n", capture_output=True, text=True)
        lines = out.stdout.splitlines()[len(load):]
        if out.returncode or len(lines) != len(queries):
            print(f"seed {seed}: exit {out.returncode}, {len(lines)} answers\n{out.stderr[-2000:]}")
            differ += 1
            continue
        lite = sqlite3.connect(":memory:")
        for s in load:
            lite.execute(s)
        for q, line in zip(queries, lines):
            total += 1
            want = [list(x) for x in lite.execute(q)]
            got = json.loads(line).get("rows", line)
            if got != want:
                differ += 1
                if differ < 4:
                    print(f"seed {seed}: {'; '.join(x for x in load if 'INSERT' not in x)}\n  {q}\n  minidb {str(got)[:300]}\n  sqlite {str(want)[:300]}")
    print(f"{total} queries, {differ} differ")
    return 1 if differ else 0


if __name__ == "__main__":
    raise SystemExit(main())
