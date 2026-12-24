#!/usr/bin/env python3
"""Area embed_queries: method together must print what single prints, and what
one statement after the other prints. Random scripts of statements that wait
in the input together are sent whole to the program three times: with
MINIDB_STATEMENTS=serial, with the default (together) and with
MINIDB_EMBED_QUERIES=single, the last two with MINIDB_STATEMENTS_MIN_US=0 so
that every pair of waiting SELECTs starts a run. The outputs must be the same
bytes. The statements ask for vectors in every way the look through a
statement may meet: embed() of literals with and without a model and a
purpose, the same text in several statements, quotes, texts of many words,
empty texts, NULL, unknown models, calls whose arguments are not literals,
calls inside strings and comments, calls that are never reached, statements
that fail, searches by embed(), and statements that end a run.

    python3 tools/probe_embed_queries.py [--bin ./minidb] [--rounds N] [--seed S]

Prints how many scripts and statements were compared and how many texts were
made in batches (so a probe that never reached the method shows); exits 1 on a
difference, on a report on standard error or a nonzero exit status
(--bin ./minidb-check, ./minidb-threads).
"""
import argparse
import os
import random
import re
import subprocess
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
WORDS = ("parcel lost late delivery refund invoice password login error crash slow search vector index table row "
         "weather sunny rain train ticket hotel room price cheap fast music piano guitar river mountain it's naïve "
         "über 北京 кот 🙂 select embed from where").split()


def quote(s):
    return "'" + s.replace("'", "''") + "'"


def text(rng, most=8):
    return " ".join(rng.choice(WORDS) for _ in range(rng.randint(1, most)))


def statement(rng, pool, models):
    t = rng.choice(pool) if rng.random() < 0.3 else text(rng, rng.choice([3, 8, 8, 30, 300]))
    pool.append(t)
    q = quote(t)
    model = quote(rng.choice(models))
    kind = rng.randrange(24)
    if kind < 6:
        return f"SELECT embed({q});"
    if kind < 9:
        return f"SELECT embed({q}, {model});"
    if kind == 9:
        return f"SELECT embed({q}, {model}, {quote(rng.choice(['query', 'document', 'nothing']))});"
    if kind == 10:
        return f"SELECT vec_distance_cosine(embed({q}), embed({quote(text(rng))})), embed( {q} ) = EMBED ({q});"
    if kind == 11:
        return f"SELECT id FROM docs ORDER BY vec_distance_cosine(v, embed({q})) LIMIT 3;"
    if kind == 12:
        return f"SELECT id, body FROM docs ORDER BY vec_distance_cosine(v, embed(body || {q})) LIMIT 2;"
    if kind == 13:
        return f"SELECT 'embed({q.replace(chr(39), chr(39) * 2)})', /* embed('in a comment') */ 1; -- embed('at the end')"
    if kind == 14:
        return f"SELECT CASE WHEN 0 THEN embed({q}) END, embed(NULL), embed({q}, NULL);"
    if kind == 15:
        return f"SELECT embed({q}, 'no_such_model');"
    if kind == 16:
        return f"SELECT embed({q}) FROM no_such_table;"
    if kind == 17:
        return f"SELECT embed({q}), embed(;"
    if kind == 18:
        return f"SELECT embed('');"
    if kind == 19:
        return f"SELECT vec_dims(embed({q}, 'potion')), embed(lower({q})) = embed({quote(t.lower())});"
    if kind == 20:
        return f"WITH q(v) AS (SELECT embed({q})) SELECT id FROM docs, q ORDER BY vec_distance_cosine(docs.v, q.v) LIMIT 2;"
    if kind == 21:
        return "SELECT 1;"
    if kind == 22:
        return f"INSERT INTO docs (body) VALUES ({q});"
    return f"SELECT embed({q}, {model}), embed({quote(text(rng))}, {model}), embed({quote(text(rng))}, {model});"


def run(binary, script, env):
    p = subprocess.run([binary, "--json"], input=script.encode("utf-8"), capture_output=True, env=env)
    made = re.search(rb"embed_queries together: (\d+) texts noted, (\d+) made in (\d+) batches", p.stderr)
    err = b"\n".join(line for line in p.stderr.splitlines() if not line.startswith(b"minidb: "))
    return p.stdout, p.returncode, err, tuple(int(g) for g in made.groups()) if made else (0, 0, 0)


def looked_through(binary, env):
    """Which calls the look through a statement takes: a script whose noted texts can be counted."""
    script = "\n".join([
        "SELECT vec_dims(embed('one two three'));",                              # 1
        "SELECT 'embed(''in a string'')', vec_dims(EMBED ( 'four''s five' ));",  # 2
        "SELECT /* embed('in a comment') */ vec_dims(Embed('six', 'minilm')); -- embed('at the end')",  # 3
        "SELECT vec_dims(embed(lower('NOT A LITERAL'))), vec_dims(embed('a' || 'b'));",
        "SELECT vec_dims(embed('one two three')), \"embed\"('quoted name') IS NULL;",  # (noted before; a quoted name is no call)
        "SELECT vec_dims(embed('seven', 'no_such_model'));",
        "SELECT vec_dims(embed('eight', 'minilm', 'query')), vec_dims(embed('nine', 'minilm', 'query', 'too many'));",  # 4
        "SELECT embedded('ten'), xembed('eleven'), vec_dims(embed(NULL)), vec_dims(embed(12));",
        "SELECT vec_dims(embed('thirteen')) FROM (SELECT 1) WHERE 0;",           # 5 (never asked for)
    ]) + "\n"
    got = run(binary, script, env)
    return got[3][0], 5


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    base = dict(os.environ)
    base.setdefault("MINIDB_MODELS", os.path.join(ROOT, "models"))
    base["MINIDB_EMBED_QUERIES_TRACE"] = "1"
    for k in ("MINIDB_STATEMENTS", "MINIDB_EMBED_QUERIES", "MINIDB_STATEMENTS_TRACE"):
        base.pop(k, None)
    models = sorted(d for d in os.listdir(base["MINIDB_MODELS"]) if os.path.isdir(os.path.join(base["MINIDB_MODELS"], d)))
    serial = dict(base, MINIDB_STATEMENTS="serial")
    together = dict(base, MINIDB_STATEMENTS_MIN_US="0")
    single = dict(base, MINIDB_STATEMENTS_MIN_US="0", MINIDB_EMBED_QUERIES="single")
    statements = texts = batches = differ = 0
    noted, expected = looked_through(args.bin, together)
    if noted != expected and "minilm" in models:
        print(f"the look through a statement noted {noted} texts of the fixed script, not {expected}")
        differ += 1
    for r in range(args.rounds):
        pool = [text(rng)]
        lines = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, body TEXT, v VECTOR(384) GENERATED ALWAYS AS (embed(body)) STORED);",
                 "INSERT INTO docs (body) VALUES " + ", ".join(f"({quote(text(rng))})" for _ in range(rng.randint(1, 12))) + ";"]
        for m in models:
            if rng.random() < 0.5:
                lines.append(f"SELECT vec_dims(embed('warm up', {quote(m)}));")  # (else the run's first statement loads it)
        lines += [statement(rng, pool, models) for _ in range(rng.randint(2, 90))]
        script = "\n".join(lines) + "\n"
        want = run(args.bin, script, serial)
        for name, env in (("together", together), ("single", single)):
            got = run(args.bin, script, env)
            if name == "together":
                texts += got[3][1]
                batches += got[3][2]
            if got[:3] == want[:3] and not got[2] and got[1] == 0:
                continue
            differ += 1
            path = f"/tmp/probe_embed_queries.{args.seed}.{r}.sql"
            with open(path, "w", encoding="utf-8") as f:
                f.write(script)
            a, b = want[0].splitlines(), got[0].splitlines()
            line = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
            print(f"{name} differs from serial: script {path}, answer {line + 1} of {len(a)} / {len(b)}; exit {got[1]}; "
                  f"{got[2][:300].decode('utf-8', 'replace')}")
        statements += len(lines)
    print(f"{args.rounds} scripts, {statements} statements, {texts} texts made in {batches} batches; {differ} differ")
    sys.exit(1 if differ else 0)


if __name__ == "__main__":
    main()
