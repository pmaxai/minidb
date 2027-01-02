#!/usr/bin/env python3
"""Exits 0 if Python's sqlite3 works out bm25() with fused multiply-adds: gcc compiles it so for ARM64, where a
product's last digits are not rounded before the sum. Its ranks are then off by a digit in the last place from those
of x86-64 (and of minidb, which rounds alike everywhere), so rows of equal rank come in another order.

    tools/sqlite_fused.py [PROBE]   PROBE, a probe's name: only if its answers depend on ranks (the scripts that run
                                    many probes only note then what such a probe finds)"""
import math
import re
import sqlite3
import sys


RANKS = re.compile(r"(probe_)?(keyword_star|search_\w+|fts_\w+|vec_shapes|mix_scores|cold_search)\b|around(_\w+)?\b")


def main():
    if len(sys.argv) > 1 and not RANKS.match(sys.argv[1]):
        return 1
    c = sqlite3.connect(":memory:")
    c.execute("CREATE VIRTUAL TABLE f USING fts5(body)")
    texts = [" ".join("abcdefg"[(i * k * k + k) % 7] for k in range(3 + i * 7 % 23)) for i in range(200)]
    c.executemany("INSERT INTO f (rowid, body) VALUES (?, ?)", list(enumerate(texts)))
    words = [t.split() for t in texts]
    mean = sum(map(len, words)) / len(words)
    score = {i: 0.0 for i, w in enumerate(words) if "a" in w and "b" in w}
    for t in "ab":
        n = sum(t in w for w in words)
        idf = math.log((len(words) - n + 0.5) / (n + 0.5))
        idf = idf if idf > 0 else 1e-6
        for i in score:
            k = float(words[i].count(t))
            score[i] += idf * ((k * (1.2 + 1.0)) / (k + 1.2 * (1 - 0.75 + 0.75 * len(words[i]) / mean)))
    return 0 if any(-1.0 * score[i] != s for i, s in c.execute("SELECT rowid, bm25(f) FROM f WHERE f MATCH 'a b'")) else 1


if __name__ == "__main__":
    sys.exit(main())
