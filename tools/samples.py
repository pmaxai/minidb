#!/usr/bin/env python3
"""Where the time goes, for machines without perf: builds minidb with the
fast build's options and line numbers (into build/samples), runs it over an
SQL file with tools/sampler.c loaded, and prints the functions most
processor time was spent in (all threads, a sample per millisecond), and
who called them.

    python3 tools/samples.py FILE.sql [--db PATH] [--top N] [--lines FUNCTION] [--runs N]

--lines: also the source lines within that function (code inlined into it
counts where it was inlined). Environment variables (MINIDB_…) are passed on.
"""
import argparse
import collections
import os
import subprocess
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "build", "samples")


def build():
    os.makedirs(OUT, exist_ok=True)
    src = sorted(f for f in os.listdir(os.path.join(ROOT, "src")) if f.endswith(".c"))
    cmd = ("gcc -std=c17 -D_GNU_SOURCE -Isrc -O2 -g -march=native -fno-omit-frame-pointer -c -o %s/%s.o src/%s")
    jobs = "\n".join(cmd % (OUT, f, f) for f in src)
    subprocess.run(["xargs", "-P", str(os.cpu_count()), "-I{}", "sh", "-c", "{}"], input=jobs, text=True, cwd=ROOT, check=True)
    exe, lib = os.path.join(OUT, "minidb"), os.path.join(OUT, "sampler.so")
    subprocess.run(["gcc", "-o", exe] + [os.path.join(OUT, f + ".o") for f in src] + ["-lm", "-lpthread"], check=True)
    subprocess.run(["gcc", "-O2", "-shared", "-fPIC", "-o", lib, os.path.join(ROOT, "tools", "sampler.c"), "-ldl"], check=True)
    return exe, lib


def places(exe, addresses):
    """address -> [(function, file:line), …], innermost first (inlined code)."""
    out = {}
    text = subprocess.run(["addr2line", "-a", "-f", "-i", "-e", exe], input="\n".join(addresses), capture_output=True,
                          text=True).stdout.splitlines()
    cur, i = None, 0
    while i < len(text):
        if text[i].startswith("0x"):
            cur = out.setdefault(int(text[i], 16), [])
            i += 1
            continue
        cur.append((text[i], os.path.basename(text[i + 1].split(" ")[0])))
        i += 2
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--db")
    ap.add_argument("--top", type=int, default=20)
    ap.add_argument("--lines")
    ap.add_argument("--runs", type=int, default=1)
    args = ap.parse_args()
    exe, lib = build()
    samples = []
    for _ in range(args.runs):
        with tempfile.NamedTemporaryFile("r") as tmp, open(args.file) as sql:
            env = dict(os.environ, LD_PRELOAD=lib, SAMPLES_OUT=tmp.name)
            env.setdefault("MINIDB_MODELS", os.path.join(ROOT, "models"))
            subprocess.run([exe, "--json"] + ([args.db] if args.db else []), stdin=sql, stdout=subprocess.DEVNULL, env=env)
            samples += [line.split() for line in open(tmp.name) if line.strip()]
    known = places(exe, sorted({a for s in samples for a in s if a.startswith("0x")}))

    def name(a):  # the function it was inlined into
        return known[int(a, 16)][-1][0] if a.startswith("0x") else a

    print("%d samples" % len(samples))
    if not samples:
        return
    for title, count in (("functions", collections.Counter(name(s[0]) for s in samples)),
                         ("with their callers", collections.Counter(" < ".join(name(a) for a in s[:4]) for s in samples))):
        print("-- %s" % title)
        for k, v in count.most_common(args.top):
            print("%5.1f%%  %s" % (100 * v / len(samples), k))
    if args.lines:
        lines = collections.Counter()
        for s in samples:
            at = known.get(int(s[0], 16), []) if s[0].startswith("0x") else []
            if at and at[-1][0] == args.lines:
                lines[at[-1][1]] += 1
        print("-- lines of %s" % args.lines)
        for k, v in lines.most_common(args.top):
            file, _, line = k.partition(":")
            try:
                text = open(os.path.join(ROOT, "src", file)).read().split("\n")[int(line) - 1].strip()
            except (OSError, ValueError, IndexError):
                text = ""
            print("%5.1f%%  %s  %s" % (100 * v / len(samples), k, text[:90]))


main()
