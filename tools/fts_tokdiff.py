#!/usr/bin/env python3
"""Compares minidb's keyword search tokenizers with SQLite's FTS5 on random
text (SPEC hard rule 2: SQLite only as the reference).

Builds unittests/test_fts_tokenize.c, which prints minidb's tokens of each
stdin line, and reads SQLite's tokens of the same lines from an fts5vocab
'instance' table (terms in token order).

Usage: python3 tools/fts_tokdiff.py [N] [seed]
"""
import json
import os
import random
import sqlite3
import subprocess
import sys
import unicodedata

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SPECS = [
    "unicode61",
    "unicode61 remove_diacritics 0",
    "unicode61 remove_diacritics 2",
    "unicode61 tokenchars _ separators x",
    "trigram",
    "trigram case_sensitive 1",
    "trigram remove_diacritics 1",
]
POOL = (
    list("abcdefXYZ0123 ,.-_'!?") * 4
    + [chr(c) for c in range(0xC0, 0x250)]
    + [chr(c) for c in range(0x300, 0x370)]
    + [chr(c) for c in range(0x370, 0x400)]
    + [chr(c) for c in range(0x400, 0x460)]
    + [chr(c) for c in range(0x1E00, 0x1F00)]
    + list("中文日本語한국어ไทย") + ["\u00a0", "\u3000", "\u2019", "\U0001F600", "\U00010400"]
    + [chr(c) for c in range(0x590, 0x700)]      # Hebrew, Arabic
    + [chr(c) for c in range(0x900, 0x980)]      # Devanagari
    + [chr(c) for c in range(0xE00, 0xE60)]      # Thai
    + [chr(c) for c in range(0x2000, 0x2070)]    # punctuation, spaces
    + [chr(c) for c in range(0xFF00, 0xFF60)]    # fullwidth forms
    + [chr(c) for c in range(0x10400, 0x10450)]  # Deseret
    + [chr(c) for c in range(0xE000, 0xE010)]    # private use (Co)
)
# Only characters assigned in Unicode 3.2: SQLite's tables come from an
# older Unicode than Python's, and unassigned code points differ.
POOL = [c for c in POOL if unicodedata.ucd_3_2_0.category(c) != "Cn"]


def sqlite_tokens(spec, lines):
    con = sqlite3.connect(":memory:")
    tok = spec.replace("'", "''")
    con.execute("CREATE VIRTUAL TABLE f USING fts5(x, tokenize = '%s')" % tok)
    con.execute("CREATE VIRTUAL TABLE v USING fts5vocab(f, 'instance')")
    for i, line in enumerate(lines):
        con.execute("INSERT INTO f(rowid, x) VALUES (?, ?)", (i + 1, line))
    out = [[] for _ in lines]
    rows = con.execute("SELECT doc, offset, term FROM v").fetchall()
    rows.sort()
    for doc, off, term in rows:
        out[doc - 1].append(term)
    return out


def minidb_tokens(exe, spec, lines):
    p = subprocess.run([exe] + spec.split(), input="\n".join(lines) + "\n",
                       capture_output=True, text=True, check=True)
    return [json.loads(x) for x in p.stdout.split("\n") if x]  # not splitlines: U+2028


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 300
    rnd = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
    exe = "/tmp/minidb_fts_tokdiff"
    srcs = [os.path.join(ROOT, "src", f) for f in sorted(os.listdir(os.path.join(ROOT, "src")))
            if f.endswith(".c") and f != "main.c"]
    subprocess.run(["gcc", "-std=c17", "-D_GNU_SOURCE", "-O1", "-I" + os.path.join(ROOT, "src"), "-o", exe,
                    os.path.join(ROOT, "unittests", "test_fts_tokenize.c")] + srcs + ["-lm", "-lpthread"],
                   check=True)
    lines = ["".join(rnd.choice(POOL) for _ in range(rnd.randint(0, 30))) for _ in range(n)]
    bad = 0
    for spec in SPECS:
        want = sqlite_tokens(spec, lines)
        got = minidb_tokens(exe, spec, lines)
        diffs = [(l, w, g) for l, w, g in zip(lines, want, got) if w != g]
        bad += len(diffs)
        print("%-40s %d/%d equal" % (spec, n - len(diffs), n))
        for l, w, g in diffs[:3]:
            print("   text  ", repr(l))
            print("   sqlite", w)
            print("   minidb", g)
    sys.exit(1 if bad else 0)


main()
