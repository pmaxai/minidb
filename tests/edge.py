#!/usr/bin/env python3
"""Checks for SPEC stage 14 (ready for edge machines).

Usage:
  python3 tests/edge.py                    # all checks that this machine can run
  python3 tests/edge.py --only threads,memory
  python3 tests/edge.py --gb 4             # memory check with a 4 GB database (default 1)
  python3 tests/edge.py --speed            # also compare the portable build's speed (bench.py --quick, slow)

Checks:
  portable  ./build.sh portable succeeds and its ./minidb passes the quick tests like the fast build
  baseline  the portable build runs on the oldest processor of its architecture (x86-64-v2 or ARMv8.0),
            under qemu user emulation; skipped without qemu-x86_64 / qemu-aarch64
  arm64     a cross-built ARM64 minidb passes the quick tests under qemu-aarch64 (on an ARM64 machine:
            the normal build); skipped without aarch64-linux-gnu-gcc and qemu-aarch64
  threads   by default the text model uses all cores; MINIDB_THREADS=1 and =2 limit it
  memory    opening a large database and answering a lookup by primary key takes less than 1 second and
            less than 100 MB; a full scan with MINIDB_MEMORY=64 gives the right answer and uses at most
            64 + 100 MB of its own memory (file pages mapped with mmap don't count)
  speed     (with --speed) the portable build is at most 10% slower than the fast build

The fast ./minidb is restored after the checks that rebuild it. Exit code 0 if no check failed.
macOS is checked by the organizer.
"""
import argparse
import json
import os
import platform
import resource
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
MINIDB = os.path.join(REPO, "minidb")
WORDS = ("time year people way day thing world school state family student group country problem hand part "
         "place case week company system program question work number night point home water room mother area "
         "money story fact month lot right study book eye job word business issue side kind head house service "
         "friend father power hour game line end member law car city community name team minute idea body "
         "parcel delivery lost order refund").split()

results = []


def report(name, status, detail=""):
    results.append((name, status, detail))
    print(f"  {name:<10} {status:<8} {detail}", flush=True)


def arch():
    m = platform.machine().lower()
    return "arm64" if m in ("aarch64", "arm64") else ("x86-64" if m in ("x86_64", "amd64") else m)


class Rebuild:
    """Build a variant of ./minidb, keep a copy of it, and put the original ./minidb back."""

    def __init__(self, work):
        self.work = work
        self.backup = os.path.join(work, "minidb-original")
        self.had = os.path.exists(MINIDB)
        if self.had:
            shutil.copy2(MINIDB, self.backup)

    def build(self, args, out_name, env=None):
        p = subprocess.run(["./build.sh"] + args, cwd=REPO, capture_output=True, text=True,
                           env=dict(os.environ, **(env or {})))
        out = os.path.join(self.work, out_name)
        ok = p.returncode == 0 and os.path.exists(MINIDB)
        if ok:
            shutil.copy2(MINIDB, out)
        self.restore()
        return ok, out, (p.stderr or p.stdout)[-600:]

    def restore(self):
        if self.had:
            shutil.copy2(self.backup, MINIDB)
        elif os.path.exists(MINIDB):
            os.remove(MINIDB)


def quick_tests(binary):
    p = subprocess.run([sys.executable, os.path.join(HERE, "run.py"), "--quick", "--bin", binary],
                       capture_output=True, text=True)
    try:
        with open("/tmp/minidb-tests/summary.json") as f:
            s = json.load(f)["stages"]
    except (OSError, ValueError, KeyError):
        return None, p.stdout[-400:]
    passed = sum(v["passed"] for v in s.values())
    total = sum(v["total"] for v in s.values())
    return (passed, total), ""


def anon_mb(pid):
    """Resident anonymous memory (heap, not file pages mapped with mmap) of a process, in MB; Linux only."""
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("RssAnon:"):
                    return int(line.split()[1]) / 1024.0
    except (OSError, ValueError):
        pass
    return 0.0


def run_measured(cmd, stdin_text, env=None, timeout=600, peak_anon=None):
    """Run cmd with stdin; return (wall seconds, cpu seconds, max RSS in MB, stdout, returncode).
    If peak_anon is a list, the highest resident anonymous memory seen (MB) is appended to it."""
    with tempfile.TemporaryFile() as fin, tempfile.TemporaryFile() as fout:
        fin.write(stdin_text.encode())
        fin.seek(0)
        t0 = time.perf_counter()
        p = subprocess.Popen(cmd, stdin=fin, stdout=fout, stderr=subprocess.DEVNULL,
                             env=dict(os.environ, **(env or {})))
        deadline = t0 + timeout
        anon = 0.0
        while True:
            if peak_anon is not None:
                anon = max(anon, anon_mb(p.pid))
            pid, status, ru = os.wait4(p.pid, os.WNOHANG)
            if pid:
                break
            if time.perf_counter() > deadline:
                p.kill()
                pid, status, ru = os.wait4(p.pid, 0)
                break
            time.sleep(0.002)
        wall = time.perf_counter() - t0
        p.returncode = os.waitstatus_to_exitcode(status)
        if peak_anon is not None:
            peak_anon.append(anon)
        fout.seek(0)
        out = fout.read().decode("utf-8", "replace")
    rss_mb = ru.ru_maxrss / 1024.0 if sys.platform != "darwin" else ru.ru_maxrss / 1048576.0
    return wall, ru.ru_utime + ru.ru_stime, rss_mb, out, p.returncode


def results_of(out):
    rows = []
    for line in out.splitlines():
        if line.strip():
            try:
                rows.append(json.loads(line))
            except ValueError:
                rows.append({"ok": False, "error": {"message": line[:200]}})
    return rows


SMOKE = """CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, v VECTOR(4));
INSERT INTO t VALUES (1, 'a', vector('[1, 0, 0, 0]')), (2, 'b', vector('[0, 1, 0, 0]')), (3, 'c', vector('[0.9, 0.1, 0, 0]'));
CREATE VECTOR INDEX t_v ON t (v) METRIC cosine;
SELECT id FROM t ORDER BY vec_distance_cosine(v, vector('[1, 0.05, 0, 0]')) LIMIT 2;
SELECT vec_dims(embed('a short sentence about a lost parcel'));
SELECT vec_dims(embed('a short sentence', 'potion'));
"""
SMOKE_WANT = [None, None, None, [[1], [3]], [[384]], None]


def smoke_ok(out):
    rows = results_of(out)
    if len(rows) != len(SMOKE_WANT):
        return False, f"expected {len(SMOKE_WANT)} result lines, got {len(rows)}"
    for i, (got, want) in enumerate(zip(rows, SMOKE_WANT)):
        if got.get("ok") is not True:
            return False, f"statement {i + 1} failed: {str(got.get('error'))[:150]}"
        if want is not None and got.get("rows") != want:
            return False, f"statement {i + 1}: expected {want}, got {got.get('rows')}"
    return True, ""


# ---------------------------------------------------------------- checks

def check_portable(rb, args):
    ok, binary, err = rb.build(["portable"], "minidb-portable")
    if not ok:
        report("portable", "FAIL", "./build.sh portable failed: " + err.strip().replace("\n", " | ")[-300:])
        return None
    port, why = quick_tests(binary)
    fast, why2 = quick_tests(MINIDB) if os.path.exists(MINIDB) else (None, "no fast build")
    if port is None:
        report("portable", "FAIL", f"quick tests did not run: {why}")
        return binary
    detail = f"quick tests: portable {port[0]}/{port[1]}" + (f", fast build {fast[0]}/{fast[1]}" if fast else "")
    good = port[0] == port[1] or (fast is not None and port[0] >= fast[0])
    report("portable", "ok" if good else "FAIL", detail)
    return binary


def check_baseline(binary):
    a = arch()
    qemu, cpu = {"x86-64": ("qemu-x86_64", "Nehalem"), "arm64": ("qemu-aarch64", "cortex-a53")}.get(a, (None, None))
    if not binary:
        report("baseline", "skipped", "no portable build")
        return
    if not qemu or not shutil.which(qemu):
        report("baseline", "skipped", f"needs {qemu or 'qemu user emulation'} (package qemu-user)")
        return
    _, _, _, out, rc = run_measured([qemu, "-cpu", cpu, binary, "--json"], SMOKE, timeout=900)
    ok, why = smoke_ok(out)
    report("baseline", "ok" if ok and rc == 0 else "FAIL",
           f"{a} on a {cpu} processor (qemu)" + ("" if ok and rc == 0 else f": {why or f'exit code {rc}'}"))


def check_arm64(rb, work):
    if arch() == "arm64":
        res, why = quick_tests(MINIDB)
        report("arm64", "ok" if res and res[0] == res[1] else "FAIL",
               f"this machine is ARM64; quick tests {res[0]}/{res[1]}" if res else why)
        return
    cc = shutil.which("aarch64-linux-gnu-gcc")
    qemu = shutil.which("qemu-aarch64")
    if not cc or not qemu:
        report("arm64", "skipped", "needs aarch64-linux-gnu-gcc and qemu-aarch64 (packages gcc-aarch64-linux-gnu, "
               "qemu-user); the organizer also tests on real ARM64 machines")
        return
    ok, binary, err = rb.build(["portable"], "minidb-arm64", env={"CC": cc})
    if not ok:
        report("arm64", "FAIL", "cross build failed: " + err.strip().replace("\n", " | ")[-300:])
        return
    sysroot = "/usr/aarch64-linux-gnu"
    wrapper = os.path.join(work, "minidb-arm64.sh")
    with open(wrapper, "w") as f:
        f.write(f'#!/bin/sh\nexec {qemu} -L {sysroot} {binary} "$@"\n')
    os.chmod(wrapper, 0o755)
    res, why = quick_tests(wrapper)
    report("arm64", "ok" if res and res[0] == res[1] else "FAIL",
           f"quick tests under qemu-aarch64: {res[0]}/{res[1]}" if res else why)


def check_threads():
    if not os.path.exists(MINIDB):
        report("threads", "FAIL", "./minidb not found")
        return
    cores = os.cpu_count() or 1
    texts = []
    for i in range(4000):
        texts.append(" ".join(WORDS[(i * 7 + j * 13) % len(WORDS)] for j in range(24)) + f" {i}")
    sql = ("CREATE TABLE d (id INTEGER PRIMARY KEY, body TEXT, v VECTOR(384) GENERATED ALWAYS AS "
           "(embed(body, 'minilm', 'document')) STORED);\nINSERT INTO d (id, body) VALUES "
           + ", ".join(f"({i}, '{t}')" for i, t in enumerate(texts)) + ";\nSELECT count(*) FROM d;\n")
    runs = {}
    for label, env in (("default", {}), ("1", {"MINIDB_THREADS": "1"}), ("2", {"MINIDB_THREADS": "2"})):
        env = dict(env)
        for k in list(os.environ):
            if k.startswith("MINIDB_") and k not in env and k != "MINIDB_MODELS":
                env[k] = ""
        wall, cpu, _, out, rc = run_measured([MINIDB, "--json"], sql, env=env)
        rows = results_of(out)
        if rc != 0 or len(rows) != 3 or not all(r.get("ok") for r in rows):
            report("threads", "FAIL", f"embedding workload failed ({label}): {str(rows[-1:])[:200]}")
            return
        runs[label] = (wall, cpu / wall if wall > 0 else 0.0)
    d, one, two = runs["default"][1], runs["1"][1], runs["2"][1]
    want_default = 0.7 * min(cores, 64) if cores <= 8 else 8.5
    problems = []
    if cores >= 2 and d < want_default:
        problems.append(f"default uses {d:.1f} cores of {cores} (want at least {want_default:.1f})")
    if one > 1.15:
        problems.append(f"MINIDB_THREADS=1 uses {one:.2f} cores")
    if two > 2.3:
        problems.append(f"MINIDB_THREADS=2 uses {two:.2f} cores")
    detail = (f"cores busy: default {d:.1f} of {cores} ({runs['default'][0]:.1f} s), MINIDB_THREADS=1 {one:.2f} "
              f"({runs['1'][0]:.1f} s), =2 {two:.2f}")
    if cores <= 8:
        detail += "; more than 8 cores is only checked on machines with 12+ cores"
    report("threads", "FAIL" if problems else "ok", detail + ("; " + "; ".join(problems) if problems else ""))


def check_memory(gb, work):
    if not os.path.exists(MINIDB):
        report("memory", "FAIL", "./minidb not found")
        return
    db = os.path.join(work, "big.db")
    rows_per_batch = 100_000
    pad = "".join(chr(97 + (i * 7) % 26) for i in range(1000))
    total_rows = int(gb * 1_000_000)
    stmts = ["CREATE TABLE big (id INTEGER PRIMARY KEY, grp INTEGER, body TEXT);"]
    for start in range(0, total_rows, rows_per_batch):
        end = min(total_rows, start + rows_per_batch)
        stmts.append(f"WITH RECURSIVE c(x) AS (SELECT {start + 1} UNION ALL SELECT x + 1 FROM c WHERE x < {end}) "
                     f"INSERT INTO big SELECT x, x % 97, hex(x) || '{pad}' FROM c;")
    t0 = time.perf_counter()
    _, _, rss_build, out, rc = run_measured([MINIDB, "--json", db], "\n".join(stmts) + "\n", timeout=3600)
    rows = results_of(out)
    if rc != 0 or len(rows) != len(stmts) or not all(r.get("ok") for r in rows):
        report("memory", "FAIL", f"could not create the {gb} GB database: {str(rows[-1:])[:200]}")
        return
    size = sum(os.path.getsize(os.path.join(work, f)) for f in os.listdir(work) if f.startswith("big.db"))
    print(f"             (created {size / 1e9:.2f} GB in {time.perf_counter() - t0:.0f} s)", flush=True)
    probe = 123457 % total_rows + 1
    want_len = len(f"{probe}".encode().hex()) + 1000
    walls, rsss = [], []
    for _ in range(3):
        wall, _, rss, out, rc = run_measured([MINIDB, "--json", db],
                                             f"SELECT length(body), grp FROM big WHERE id = {probe};\n", timeout=600)
        got = results_of(out)
        if rc != 0 or not got or got[0].get("rows") != [[want_len, probe % 97]]:
            report("memory", "FAIL", f"lookup after opening gave {str(got)[:200]}")
            return
        walls.append(wall)
        rsss.append(rss)
    wall, rss = sorted(walls)[1], max(rsss)
    n = total_rows
    want = [[n, sum(len(f"{x}".encode().hex()) for x in range(1, n + 1)) + 1000 * n,
             sum(x % 97 for x in range(1, n + 1))]]
    anon = []
    swall, _, srss, out, rc = run_measured([MINIDB, "--json", db],
                                           "SELECT count(*), sum(length(body)), sum(grp) FROM big;\n",
                                           env={"MINIDB_MEMORY": "64"}, timeout=1800, peak_anon=anon)
    sanon = anon[0] if anon else 0.0
    got = results_of(out)
    scan_ok = rc == 0 and got and got[0].get("rows") == want
    problems = []
    if wall >= 1.0:
        problems.append(f"open + lookup took {wall:.2f} s (limit 1 s)")
    if rss >= 100:
        problems.append(f"open + lookup used {rss:.0f} MB (limit 100 MB)")
    if not scan_ok:
        problems.append(f"full scan with MINIDB_MEMORY=64 gave {str(got)[:120]}")
    if sys.platform.startswith("linux") and sanon > 64 + 100:
        problems.append(f"full scan with MINIDB_MEMORY=64 used {sanon:.0f} MB of its own memory (limit 64 MB "
                        "for caches + 100 MB)")
    report("memory", "FAIL" if problems else "ok",
           f"{size / 1e9:.2f} GB database: open + lookup {wall:.3f} s, {rss:.0f} MB; full scan with MINIDB_MEMORY=64 "
           f"{swall:.1f} s, {sanon:.0f} MB own memory ({srss:.0f} MB including mapped file pages)" + ("; " + "; ".join(problems) if problems else ""))


def check_speed(portable):
    if not portable:
        report("speed", "skipped", "no portable build")
        return
    totals = {}
    for label, binary in (("fast", MINIDB), ("portable", portable)):
        csv_path = os.path.join(tempfile.gettempdir(), f"edge-bench-{label}.csv")
        if os.path.exists(csv_path):
            os.remove(csv_path)
        subprocess.run([sys.executable, os.path.join(HERE, "bench.py"), "--quick", "--skip", "vec1m",
                        "--bin", binary, "--csv", csv_path], capture_output=True, text=True)
        import csv
        with open(csv_path) as f:
            totals[label] = {r["benchmark"]: float(r["seconds"]) for r in csv.DictReader(f)
                             if r["status"] == "ok" and r["seconds"]}
    common = sorted(set(totals["fast"]) & set(totals["portable"]))
    if not common:
        report("speed", "FAIL", "no benchmark ran with both builds")
        return
    ratios = [totals["portable"][k] / max(totals["fast"][k], 1e-9) for k in common]
    geo = 1.0
    for x in ratios:
        geo *= x
    geo **= 1.0 / len(ratios)
    report("speed", "ok" if geo <= 1.10 else "FAIL",
           f"portable / fast over {len(common)} benchmarks: {geo:.3f} (geometric mean; at most 1.10)")


def main():
    ap = argparse.ArgumentParser(description="Stage 14 checks (edge machines).")
    ap.add_argument("--only", help="comma-separated: portable, baseline, arm64, threads, memory, speed")
    ap.add_argument("--gb", type=float, default=1.0, help="size of the database for the memory check (default 1)")
    ap.add_argument("--speed", action="store_true", help="also compare the portable build's speed")
    args = ap.parse_args()
    want = set(args.only.split(",")) if args.only else {"portable", "baseline", "arm64", "threads", "memory"}
    if args.speed:
        want.add("speed")
    print(f"minidb edge checks on {arch()}, {os.cpu_count()} cores")
    work = tempfile.mkdtemp(prefix="minidb-edge-")
    rb = Rebuild(work)
    portable = None
    try:
        if want & {"portable", "baseline", "speed"}:
            portable = check_portable(rb, args)
        if "baseline" in want:
            check_baseline(portable)
        if "arm64" in want:
            check_arm64(rb, work)
        if "threads" in want:
            check_threads()
        if "memory" in want:
            check_memory(args.gb, work)
        if "speed" in want:
            check_speed(portable)
    finally:
        rb.restore()
        shutil.rmtree(work, ignore_errors=True)
    failed = [r for r in results if r[1] == "FAIL"]
    print(f"  {len(results) - len(failed)} of {len(results)} checks without failure"
          + (f"; failed: {', '.join(r[0] for r in failed)}" if failed else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
