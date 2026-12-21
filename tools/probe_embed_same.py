#!/usr/bin/env python3
"""A text's vector must not depend on what is computed next to it: random
texts of 1 to 240 words embedded each in a process of its own, one after
the other in a session, all in one statement (batches on all threads) and
in another order on one thread must give the same bits.

    python3 tools/probe_embed_same.py [--bin B] [--model M] [--texts N] [--seed S]
(exit 1 on a difference; run it once per embed method: MINIDB_EMBED=…)
"""
import argparse
import json
import os
import random
import subprocess
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--model", default="minilm")
    ap.add_argument("--texts", type=int, default=60)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    vocab = json.load(open(os.path.join(ROOT, "models", args.model, "tokenizer.json"), encoding="utf-8"))["model"]["vocab"]
    words = [w for w in vocab if w.isalpha() and w.isascii()]
    texts = [" ".join(rng.choice(words) for _ in range(rng.choice([1, 2, 3, 5, 14, 15, 30, 45, 60, 120, 240])))
             for _ in range(args.texts)]

    def run(sql, **env):
        out = subprocess.run([args.bin, "--json"], input=sql.encode(), capture_output=True, env={**os.environ, **env}).stdout
        return [r[0] for line in out.decode().splitlines() for r in json.loads(line)["rows"]]

    def one(t):
        return "SELECT hex(embed('%s', '%s'));" % (t, args.model)

    def many(ts):
        return "SELECT hex(embed(column1, '%s')) FROM (VALUES %s);" % (args.model, ", ".join("('%s')" % t for t in ts))

    batch = run(many(texts))
    order = rng.sample(range(len(texts)), len(texts))
    other = run(many([texts[i] for i in order]), MINIDB_THREADS="1")
    ways = {"alone": [run(one(t))[0] for t in texts[:12]], "one after the other": run("".join(map(one, texts))),
            "in another order on one thread": [other[order.index(i)] for i in range(len(texts))]}
    bad = 0
    for way, got in ways.items():
        n = sum(a != b for a, b in zip(batch, got))
        bad += n
        print("%d texts %s: %d differ from one batch" % (len(got), way, n))
    sys.exit(1 if bad or len(batch) != len(texts) else 0)


main()
