#!/bin/sh
# Before a commit: fast build and the full tests, then the checking build,
# the unit tests, the SQL regressions (unittests/sql), short runs of probes
# (gate_probes.sh, cold_probes.sh) and the quick checking run; exits 1
# at the first failure, so `tools/gate.sh && git commit …` commits only
# what passed. Leaves the fast build in ./minidb.
cd "$(dirname "$0")/.." || exit 1
./build.sh > /tmp/gate.build 2>&1 || { echo "gate: build failed (/tmp/gate.build)"; exit 1; }
python3 tests/run.py > /tmp/gate.run 2>&1
tail -n 1 /tmp/gate.run
grep -q "total.*100.0%" /tmp/gate.run || { echo "gate: tests failed (/tmp/gate.run)"; exit 1; }
# the sources that changed: other compilers, and macOS
if command -v clang > /dev/null; then
    changed=$( (git diff --name-only --diff-filter=d HEAD -- src; git ls-files -o --exclude-standard -- src) | grep '\.c$')
    if [ -n "$changed" ]; then
        tools/warnings.sh $changed > /tmp/gate.wa 2>&1 || { echo "gate: warnings:"; head -20 /tmp/gate.wa; exit 1; }
        tools/macos.sh $changed > /tmp/gate.mac 2>&1 || { echo "gate: macos.sh failed:"; head -20 /tmp/gate.mac; exit 1; }
    fi
fi
# area statements: the methods parallel, ahead and batched print what serial prints (every test file as one
# script; loads of long statements in pieces)
python3 tools/statements_diff.py > /tmp/gate.sd 2>&1 || { echo "gate: statements_diff failed (/tmp/gate.sd)"; exit 1; }
# area row_write: the methods values and cells write the same file, byte for byte
python3 tools/row_write_same.py --loads 3 > /tmp/gate.rw 2>&1 || { echo "gate: row_write_same failed (/tmp/gate.rw)"; exit 1; }
python3 tools/statements_ahead.py --seeds 3 > /tmp/gate.sa 2>&1 || { echo "gate: statements_ahead failed (/tmp/gate.sa)"; exit 1; }
# method batched: no answer is left behind (bursts answered whole, quick answers before slow statements, a late reader)
python3 tools/statements_batches.py > /tmp/gate.sb 2>&1 || { echo "gate: statements_batches failed (/tmp/gate.sb)"; exit 1; }
# waiting statements on a file just opened, also while another process commits
python3 tools/statements_open.py --seed $(($(date +%s) % 1000000)) --rounds 20 --commits 10 > /tmp/gate.so 2>&1 || { echo "gate: statements_open failed:"; tail -n 8 /tmp/gate.so | cut -c1-400; exit 1; }
./build.sh check > /tmp/gate.cbuild 2>&1 || { echo "gate: checking build failed (/tmp/gate.cbuild)"; exit 1; }
tools/unit_tests.sh > /tmp/gate.ut 2>&1 || { echo "gate: unit tests failed:"; tail -n 8 /tmp/gate.ut; exit 1; }
sh tools/sql_regress.sh > /tmp/gate.sr 2>&1 || { echo "gate: sql_regress failed:"; grep FAIL /tmp/gate.sr; exit 1; }
tools/gate_probes.sh || { echo "gate: probes failed"; exit 1; }
# a process for each query, tables of 40 rows counted as large: what is read of a file only in part
tools/cold_probes.sh > /tmp/gate.cold 2>&1 || { echo "gate: cold_probes failed:"; tail -n 12 /tmp/gate.cold | cut -c1-600; exit 1; }
# the same with all queries between two changes in one process, side by side
MINIDB_COLD_TOGETHER=1 tools/cold_probes.sh > /tmp/gate.colt 2>&1 || { echo "gate: cold_probes, MINIDB_COLD_TOGETHER=1, failed:"; tail -n 12 /tmp/gate.colt | cut -c1-600; exit 1; }
tools/races.sh > /tmp/gate.races 2>&1 || { echo "gate: races.sh failed:"; tail -n 25 /tmp/gate.races; exit 1; }
tools/few_rows.sh --short > /tmp/gate.few 2>&1 || { echo "gate: few_rows --short failed:"; cat /tmp/gate.few; exit 1; }
python3 tests/run.py --check --quick > /tmp/gate.rc 2>&1
tail -n 1 /tmp/gate.rc
grep -q "total.*100.0%" /tmp/gate.rc || { echo "gate: checking run failed (/tmp/gate.rc)"; exit 1; }
./build.sh > /dev/null 2>&1
echo "gate: ok"
