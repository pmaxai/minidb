#!/usr/bin/env python3
"""Several minidb processes on one file, taking turns, against a model.

Each session is a ./minidb --json process. Random statements go to random
sessions; a small model of SPEC stage 15 (snapshots, one writer,
write_conflict, database_busy, branches) says what each answer must be.
Sessions are killed with kill -9 now and then; PRAGMA integrity_check
must stay "ok" (no page lost or used twice).

  tools/probe_procs.py [--bin ./minidb] [--seed N] [--steps N] [--rounds N]
"""
import argparse
import json
import os
import random
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Session:
    def __init__(self, binary, path, branch):
        args = [binary, "--json"] + (["--branch", branch] if branch != "main" else []) + [path]
        env = dict(os.environ, MINIDB_BUSY_TIMEOUT="0")
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
        self.branch = branch
        self.uid = None         # identity of the branch object in the model
        self.txn = False
        self.snap = None        # {table: {id: (a, b)}} of the open transaction
        self.base = None        # commit number the snapshot is from
        self.lock = False
        self.wrote = False

    def ask(self, sql):
        self.p.stdin.write((sql + ";\n").encode())
        self.p.stdin.flush()
        line = self.p.stdout.readline()
        if not line:
            raise RuntimeError(f"session died (exit {self.p.wait()}) at: {sql[:200]}")
        return json.loads(line)


class Model:
    def __init__(self):
        self.commit = 0
        self.branches = {"main": {}}
        self.ids = {"main": 1}
        self.next_id = 2


def copy_state(state):
    return {t: dict(rows) for t, rows in state.items()}


def fail(msg, log):
    print("FAILED:", msg)
    for line in log[-30:]:
        print("   ", line[:300])
    sys.exit(1)


def run_round(binary, seed, steps):
    r = random.Random(seed)
    tmp = tempfile.mkdtemp(prefix="minidb-procs-")
    path = os.path.join(tmp, "p.db")
    m = Model()
    log = []
    sessions = []

    def open_session(branch="main"):
        s = Session(binary, path, branch)
        s.uid = m.ids[branch]
        s.ask("SELECT 1")  # (the process has the file open from here on)
        sessions.append(s)
        return s

    def ask(s, sql):
        got = s.ask(sql)
        log.append(f"s{sessions.index(s)}[{s.branch}] {sql[:160]} -> {json.dumps(got)[:120]}")
        return got

    for _ in range(3):
        open_session()

    def holder():
        return next((x for x in sessions if x.lock), None)

    def gone(s):
        return m.ids.get(s.branch) != s.uid

    def state_for_read(s):
        """The state a statement of s sees now (fixing the snapshot)."""
        if s.txn:
            if s.snap is None:
                s.snap = copy_state(m.branches[s.branch])
                s.base = m.commit
            return s.snap
        return m.branches[s.branch]

    def want_code(got, code, what):
        have = got.get("error", {}).get("code") if not got["ok"] else "ok"
        if have != code:
            fail(f"{what}: expected {code}, got {json.dumps(got)[:300]}", log)

    def write(s, sql, change, ok_changes=None):
        """change(state) applies the statement to a state."""
        got = ask(s, sql)
        h = holder()
        if gone(s) and not s.snap:
            want_code(got, "database_busy" if h and h is not s else "no_such_branch", sql)
            return
        if h and h is not s:
            want_code(got, "database_busy", sql)
            return
        if s.txn and not s.lock and s.snap is not None and s.base != m.commit:
            want_code(got, "write_conflict", sql)
            return
        st = state_for_read(s)
        if s.txn:
            s.lock = True
            n = change(st)
            s.wrote = s.wrote or n != 0
        else:
            st = copy_state(st)
            n = change(st)
            m.branches[s.branch] = st
            m.commit += n != 0  # (a statement that changed nothing commits nothing)
        want_code(got, "ok", sql)
        if n is not None and got.get("changes") != n:
            fail(f"{sql[:100]}: changes {got.get('changes')}, expected {n}", log)

    def check_table(s, st, t):
        got = ask(s, f"SELECT id, a, b FROM {t} ORDER BY id")
        want = [[k, v[0], v[1]] for k, v in sorted(st[t].items())]
        if not got["ok"] or got["rows"] != want:
            have = got.get("rows") or []
            diff = [x for x in zip(have, want) if x[0] != x[1]][:3]
            fail(f"{t}: {len(have)} rows, expected {len(want)}; first differences {str(diff)[:300]} {got.get('error')}", log)

    def text(n):
        return "".join(r.choice("abcdefgh") for _ in range(8)) * n

    for step in range(steps):
        s = r.choice(sessions)
        op = r.random()
        lost = gone(s) and s.snap is None
        if lost and op > 0.2:
            got = ask(s, "SELECT count(*) FROM minidb_schema")
            want_code(got, "no_such_branch", "a statement on a dropped branch")
            if s.txn:
                ask(s, "ROLLBACK")
                s.txn = False
            b = r.choice(list(m.branches))
            want_code(ask(s, f"USE BRANCH {b}"), "ok", "USE BRANCH")
            s.branch, s.uid = b, m.ids[b]
            continue
        st = m.branches.get(s.branch) if s.snap is None else s.snap
        tables = sorted(st) if st is not None else []
        t = r.choice(tables) if tables else None
        if op < 0.03 and len(sessions) > 1:  # kill one, open another
            log.append(f"kill s{sessions.index(s)}")
            s.p.kill()
            s.p.wait()
            sessions.remove(s)
            open_session(r.choice(list(m.branches)))
        elif op < 0.10:
            if s.txn:
                got = ask(s, r.choice(["COMMIT", "COMMIT", "ROLLBACK"]))
                want_code(got, "ok", "end of transaction")
                if log[-1].find("] COMMIT") >= 0 and s.lock:
                    m.branches[s.branch] = s.snap
                    m.commit += s.wrote
                s.txn, s.snap, s.lock, s.wrote = False, None, False, False
            else:
                want_code(ask(s, "BEGIN"), "ok", "BEGIN")
                s.txn = True
        elif op < 0.14:
            name = f"t{r.randint(0, 3)}"
            if st is not None and name in st:
                if s.txn and name not in m.branches.get(s.branch, {}):
                    continue  # (created and dropped: maybe nothing is left to commit)
                write(s, f"DROP TABLE {name}", lambda x: [x.pop(name), None][1])
            elif not lost:
                key = r.choice(["", ", UNIQUE (a, id)"])
                write(s, f"CREATE TABLE {name} (id INTEGER PRIMARY KEY, a INTEGER, b TEXT{key})",
                      lambda x: x.update({name: {}}))
        elif op < 0.17 and not lost:
            if r.random() < 0.6 and len(m.branches) < 5:
                name = f"b{r.randint(0, 9)}"
                if name in m.branches:
                    continue
                # CREATE BRANCH copies the committed state, also inside a transaction
                got = ask(s, f"CREATE BRANCH {name}")
                h = holder()
                if h and h is not s:
                    want_code(got, "database_busy", "CREATE BRANCH")
                elif s.txn and not s.lock and s.snap is not None and s.base != m.commit:
                    want_code(got, "write_conflict", "CREATE BRANCH")
                else:
                    want_code(got, "ok", "CREATE BRANCH")
                    state_for_read(s)
                    s.lock = s.lock or s.txn
                    m.branches[name] = copy_state(m.branches[s.branch])
                    m.ids[name] = m.next_id
                    m.next_id += 1
                    m.commit += 1
                    s.base = m.commit
            else:
                others = [b for b in m.branches if b not in ("main", s.branch)]
                if not others:
                    continue
                name = r.choice(others)
                got = ask(s, f"DROP BRANCH {name}")
                h = holder()
                if h and h is not s:
                    want_code(got, "database_busy", "DROP BRANCH")
                elif s.txn and not s.lock and s.snap is not None and s.base != m.commit:
                    want_code(got, "write_conflict", "DROP BRANCH")
                else:
                    want_code(got, "ok", "DROP BRANCH")
                    state_for_read(s)
                    s.lock = s.lock or s.txn
                    del m.branches[name], m.ids[name]
                    m.commit += 1
                    s.base = m.commit
        elif op < 0.20 and not s.txn:
            b = r.choice(list(m.branches))
            want_code(ask(s, f"USE BRANCH {b}"), "ok", "USE BRANCH")
            s.branch, s.uid = b, m.ids[b]
        elif t is None or lost:
            continue
        elif op < 0.40:
            n = r.choice([1, 1, 1, 3, 40, 800])
            top = max(st[t], default=0)
            base = r.choice([top + 1, r.randint(1, 5000), r.randint(1, 5000)])
            big = 700 if n < 5 and r.random() < 0.2 else r.randint(0, 9)
            rows = {base + k: (r.randint(0, 99), text(big)) for k in range(n)}
            vals = ", ".join(f"({k}, {a}, '{b}')" for k, (a, b) in rows.items())
            write(s, f"INSERT OR REPLACE INTO {t} VALUES {vals}", lambda x: x[t].update(rows))
        elif op < 0.52:
            lo = r.randint(1, 5000)
            hi = lo + r.choice([0, 0, 10, 300, 5000])

            def upd(x):
                hit = [k for k in x[t] if lo <= k <= hi]
                for k in hit:
                    x[t][k] = (x[t][k][0] + 1, x[t][k][1])
                return len(hit)
            write(s, f"UPDATE {t} SET a = a + 1 WHERE id BETWEEN {lo} AND {hi}", upd)
        elif op < 0.60:
            lo = r.randint(1, 5000)
            hi = lo + r.choice([0, 0, 10, 300, 3000])

            def dele(x):
                hit = [k for k in x[t] if lo <= k <= hi]
                for k in hit:
                    del x[t][k]
                return len(hit)
            write(s, f"DELETE FROM {t} WHERE id BETWEEN {lo} AND {hi}", dele)
        elif op < 0.62:
            got = ask(s, "PRAGMA integrity_check")
            h = holder()
            if h and h is not s:
                want_code(got, "database_busy", "integrity_check")
            elif s.txn and not s.lock and s.snap is not None and s.base != m.commit:
                want_code(got, "write_conflict", "integrity_check")
            else:
                state_for_read(s)
                s.lock = s.lock or s.txn
                if got.get("rows") != [["ok"]]:
                    fail(f"integrity_check: {json.dumps(got)[:600]}", log)
        elif op < 0.80:
            k = r.choice(sorted(st[t])) if st[t] and r.random() < 0.8 else r.randint(1, 6000)
            got = ask(s, f"SELECT a, b FROM {t} WHERE id = {k}")
            now = state_for_read(s)
            want = [list(now[t][k])] if k in now[t] else []
            if got.get("rows") != want:
                fail(f"lookup of {t}.{k}: {str(got)[:200]}, expected {str(want)[:200]}", log)
        else:
            check_table(s, state_for_read(s), t)
    # what a new process reads
    for s in sessions:
        s.p.kill()
        s.p.wait()
    for b in m.branches:
        s = Session(binary, path, b)
        sessions.append(s)
        got = ask(s, "PRAGMA integrity_check")
        if got.get("rows") != [["ok"]]:
            fail(f"integrity_check at the end: {json.dumps(got)[:600]}", log)
        for t in m.branches[b]:
            check_table(s, m.branches[b], t)
        s.p.stdin.close()
        if s.p.wait() != 0:
            fail(f"exit code {s.p.returncode}", log)
    for f in os.listdir(tmp):
        os.unlink(os.path.join(tmp, f))
    os.rmdir(tmp)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "minidb"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--steps", type=int, default=600)
    ap.add_argument("--rounds", type=int, default=20)
    a = ap.parse_args()
    for k in range(a.rounds):
        print(f"round seed {a.seed + k}", flush=True)
        run_round(os.path.abspath(a.bin), a.seed + k, a.steps)
    print("ok")


if __name__ == "__main__":
    main()
