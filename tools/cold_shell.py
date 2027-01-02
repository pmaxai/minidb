#!/usr/bin/env python3
"""A stand-in for `minidb --json` in which every query has a process of its
own: what changes data goes to one session as usual, but each SELECT,
VALUES or WITH … SELECT outside a transaction is answered by a new process on
the same file, which finds the tables cold. So any probe or the public tests
try the paths that read parts of a file:

    MINIDB_BIN=./minidb tools/probe_nested.py --bin tools/cold_shell.py
    MINIDB_BIN=… python3 tests/run.py --bin "$PWD/tools/cold_shell.py" --quick

(best with a build with small limits, see tools/small_limits.sh: tables of
40 rows then count as large). With MINIDB_COLD_WRITES=1 statements that change
something have a process of their own, too, and a transaction has one from BEGIN
to its end. With MINIDB_COLD_DIRTY=1 the process of a query first begins a
transaction that changes a few rows of each table to what they were, so that
part of it is in memory and part in the file. With MINIDB_COLD_TOGETHER=1 the
queries between two changes go to one new process, all at once: its threads
answer them side by side, from tables that are in the file at first and read
whole by one of them in the end. MINIDB_COLD_LOG=FILE notes what died.
Other modes than --json run the program itself.
"""
import json
import os
import re
import select
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BIN = os.environ.get("MINIDB_BIN") or os.path.join(ROOT, "minidb")
# what only the session knows
SESSION = re.compile(r"\b(changes|total_changes|last_insert_rowid)\s*\(", re.I)
WORD = re.compile(r"(?:\s+|--[^\n]*\n?|/\*.*?(?:\*/|$))*([A-Za-z]*)", re.S)


def blank(s):
    return re.sub(r"[^\n]", " ", s)


def open_trigger(s):
    """Is the ';' after s one inside CREATE TRIGGER … BEGIN …; END;?"""
    if not re.match(r"[^A-Za-z]*(?:--[^\n]*\n\s*)*\s*CREATE\s+(?:TEMP\s+|TEMPORARY\s+)?TRIGGER\b", s, re.I):
        return False
    return bool(re.search(r"\bBEGIN\b", s, re.I)) and not re.search(r";\s*END\s*$", re.sub(r"--[^\n]*(\n|$)|/\*.*?\*/", " ", s, flags=re.S), re.I)


class Splitter:
    """Finds the ends of statements in text that comes in pieces."""

    def __init__(self):
        self.text, self.at, self.inside = "", 0, None

    def feed(self, s):
        self.text += s
        out, i, t = [], self.at, self.text
        start = 0
        while i < len(t):
            c = t[i]
            if self.inside:
                if self.inside == "--":
                    if c == "\n":
                        self.inside = None
                elif self.inside == "/*":
                    if c == "*" and i + 1 >= len(t):
                        break
                    if t.startswith("*/", i):
                        self.inside = None
                        i += 1
                elif c == self.inside:
                    self.inside = None  # (a doubled quote starts it again)
            elif c in "'\"`":
                self.inside = c
            elif c == "[":
                self.inside = "]"
            elif c in "-/" and i + 1 >= len(t):
                break
            elif t.startswith("--", i) or t.startswith("/*", i):
                self.inside = t[i:i + 2]
                i += 1
            elif c == ";" and not open_trigger(t[start:i]):
                out.append(t[start:i + 1])
                start = i + 1
            i += 1
        self.text, self.at = t[start:], i - start
        return out


def statements(splitter, first=None, idle=None):
    """The statements of standard input, each as soon as it is there. first:
    called with the text that came at once (all of it, if the input is not a
    conversation) before the first one; idle: when there is no more for now."""
    rest, text = b"", ""
    while True:
        if idle and not select.select([0], [], [], 0.02)[0]:
            idle()
        piece = os.read(0, 1 << 20)
        while first and piece and select.select([0], [], [], 0.05)[0]:
            more = os.read(0, 1 << 20)
            piece += more
            if not more:
                break
        rest += piece
        cut = len(rest)
        if piece:  # (not in the middle of a character)
            while cut and len(rest) - cut < 4 and rest[cut - 1] & 0xC0 == 0x80:
                cut -= 1
            if cut and rest[cut - 1] >= 0xC0:
                cut -= 1
            else:
                cut = len(rest)
        text, rest = rest[:cut].decode("utf-8", "surrogateescape"), rest[cut:]
        if first:
            first(text)
            first = None
        yield from splitter.feed(text)
        if not piece:
            return


class Shell:
    def __init__(self, args, path):
        self.args, self.path, self.branch = args, path, None
        if "--branch" in args:
            self.branch = args[args.index("--branch") + 1]
        self.session = subprocess.Popen([BIN, *args, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.done = ""  # the text so far, blank
        self.depth = 0
        self.stay = False
        self.writes = bool(os.environ.get("MINIDB_COLD_WRITES"))
        self.settings, self.txn = "", None  # (PRAGMAs for each process; the process of the open transaction)
        self.dirt = None if os.environ.get("MINIDB_COLD_DIRTY") else ""  # (None: not known since the last change)
        self.together = bool(os.environ.get("MINIDB_COLD_TOGETHER"))
        self.batch, self.before = [], ""  # (queries not asked yet, and the text before the first)

    def own(self, sql, word):
        if self.depth or self.stay or SESSION.search(sql):
            return False
        if word == "WITH":
            return not re.search(r"\b(INSERT|UPDATE|DELETE|REPLACE)\b", re.sub(r"'[^']*'", "", sql), re.I)
        return word in ("SELECT", "VALUES")

    def run(self, sql):
        word = WORD.match(sql).group(1).upper()
        empty = not re.sub(r"--[^\n]*|/\*.*?\*/|[\s;]", "", sql, flags=re.S)
        if self.together and not empty and self.own(sql, word):
            self.feed(blank(sql))
            if not self.batch:
                self.before = self.done
            self.batch.append(sql)
            self.done += blank(sql)
            if len(self.batch) == 200:
                self.ask()
            return
        self.ask()
        if empty:
            self.feed(sql)
        elif self.writes and self.alone(sql, word):
            pass
        elif self.own(sql, word):
            self.feed(blank(sql))
            args = self.arguments()
            if self.dirt is None:
                self.dirt = self.changes()
            p = subprocess.run([BIN, *args, self.path], input=(self.dirt + self.done + sql).encode("utf-8", "surrogateescape"), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            sys.stderr.buffer.write(p.stderr)
            if p.returncode or p.stdout.count(b"\n") != 1 + self.dirt.count(";"):
                self.died(sql, p)
            sys.stdout.buffer.write(p.stdout.splitlines(keepends=True)[-1])
        else:
            self.feed(sql)
            line = self.session.stdout.readline()
            sys.stdout.buffer.write(line)
            self.follow(sql, word, line.startswith(b'{"ok": true'))
            if self.dirt:
                self.dirt = None
        sys.stdout.buffer.flush()
        self.done += blank(sql)

    def ask(self):
        """The queries of the batch, in one process."""
        if not self.batch:
            return
        sql, n = "".join(self.batch), len(self.batch)
        self.batch = []
        env = dict(os.environ, MINIDB_STATEMENTS_MIN_US="0")
        env.setdefault("MINIDB_THREADS", "4")
        p = subprocess.run([BIN, *self.arguments(), self.path], input=(self.before + sql).encode("utf-8", "surrogateescape"), stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        sys.stderr.buffer.write(p.stderr)
        if p.returncode or p.stdout.count(b"\n") != n:
            self.died(sql, p)
        sys.stdout.buffer.write(p.stdout)
        sys.stdout.buffer.flush()

    def changes(self):
        """BEGIN and statements that change something of each table and leave it as it was."""
        out = "BEGIN; "
        p = subprocess.run([BIN, *self.arguments(), self.path], input=b"SELECT type, name, tbl_name, sql FROM sqlite_schema;", stdout=subprocess.PIPE)
        d = json.loads(p.stdout)
        rows = d.get("rows", [])
        fired = {r[2] for r in rows if r[0] == "trigger"}
        for kind, name, _, sql in rows:
            if kind != "table" or not sql or name in fired or re.search(r"[;\n]", name) or name.startswith("sqlite_"):
                continue
            p = subprocess.run([BIN, *self.arguments(), self.path], input=f"SELECT name FROM pragma_table_info('{name}') WHERE type NOT LIKE 'INTEGER' LIMIT 1;".encode(), stdout=subprocess.PIPE)
            cols = json.loads(p.stdout).get("rows", [])
            t = '"' + name + '"'
            if cols:
                c = '"' + cols[0][0] + '"'
                by = c if re.search(r"WITHOUT\s+ROWID", sql, re.I) else "rowid"
                out += f"UPDATE {t} SET {c} = {c} WHERE {by} = (SELECT max({by}) FROM {t}); "
                out += f"UPDATE {t} SET {c} = {c} WHERE {by} = (SELECT min({by}) FROM {t}); "
            out += f"INSERT INTO {t}(rowid) VALUES (4611686018427387905); DELETE FROM {t} WHERE rowid = 4611686018427387905; "
        return out

    def arguments(self):
        args = [a for i, a in enumerate(self.args) if a != "--branch" and (i == 0 or self.args[i - 1] != "--branch")]
        return args + ["--branch", self.branch] if self.branch else args

    def alone(self, sql, word):
        """In a process of its own, or in that of the open transaction; False: not this one."""
        if not self.txn and (self.stay or SESSION.search(sql) or word == "USE" or re.search(r"\bTEMP(ORARY)?\b", sql, re.I)):
            self.stay = self.stay or word != "USE"  # (what is TEMP, changes(): the session has it from here on)
            if self.settings:
                self.session.stdin.write(self.settings.encode())
                self.session.stdin.flush()
                for _ in range(self.settings.count(";")):
                    self.session.stdout.readline()
                self.settings = ""
            return False
        self.feed(blank(sql))
        p, first = self.txn, ""
        if not p:
            p = subprocess.Popen([BIN, *self.arguments(), self.path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            first = self.settings + self.done
        p.stdin.write((first + sql).encode("utf-8", "surrogateescape"))
        p.stdin.flush()
        if first:
            for _ in range(self.settings.count(";")):
                p.stdout.readline()
        line = p.stdout.readline()
        ok = line.startswith(b'{"ok": true')
        if word == "PRAGMA" and "=" in sql and ok:
            self.settings += re.sub(r"\s+", " ", re.sub(r"--[^\n]*|/\*.*?\*/", " ", sql, flags=re.S)).strip()
        else:
            self.follow(sql, word, ok)
        self.txn = p if self.depth else None
        if not self.txn or not line:
            out, err = p.communicate()
            sys.stderr.buffer.write(err)
            if p.returncode or out or not line:
                self.died(sql, subprocess.CompletedProcess([], p.returncode, line + out, err))
        sys.stdout.buffer.write(line)
        return True

    def died(self, sql, p):
        log = os.environ.get("MINIDB_COLD_LOG")
        if log:
            keep = tempfile.mkdtemp(prefix="cold-", dir=os.path.dirname(os.path.abspath(log)))
            subprocess.run(["cp", self.path, keep + "/x.db"])
            with open(keep + "/x.sql", "w", errors="surrogateescape") as f:
                f.write(sql)
            with open(log, "a", errors="surrogateescape") as f:
                f.write(f"{keep}: exit {p.returncode}, {len(p.stdout.splitlines())} lines: {sql[:300]!r}\n{p.stderr[-3000:].decode(errors='replace')}\n")
        sys.stdout.buffer.flush()
        os.kill(os.getpid(), 11)

    def feed(self, s):
        try:
            self.session.stdin.write(s.encode("utf-8", "surrogateescape"))
            self.session.stdin.flush()
        except BrokenPipeError:
            pass

    def follow(self, sql, word, ok):
        """Transactions, the branch, settings of the session."""
        if not ok:
            return
        if word == "BEGIN" or word == "SAVEPOINT":
            self.depth += 1
        elif word in ("COMMIT", "END") or (word == "ROLLBACK" and not re.search(r"\bTO\b", sql, re.I)):
            self.depth = 0
        elif word == "RELEASE":
            self.depth = max(self.depth - 1, 0)
        elif word == "USE":
            m = re.search(r"USE\s+BRANCH\s+(\"[^\"]*\"|\w+)", sql, re.I)
            self.branch = m.group(1).strip('"') if m else self.branch
        elif word in ("PRAGMA", "SET") and "=" in sql:
            self.stay = True


def main():
    args = sys.argv[1:]
    if "--json" not in args:
        os.execv(BIN, [BIN, *args])
    i, path = 0, None
    keep = []
    while i < len(args):
        if args[i] == "--branch":
            keep += args[i:i + 2]
            i += 2
            continue
        if args[i].startswith("--"):
            keep.append(args[i])
        else:
            path = args[i]
        i += 1
    with tempfile.TemporaryDirectory() as tmp:
        sh = Shell(keep, path or os.path.join(tmp, "x.db"))
        sp = Splitter()
        for sql in statements(sp, idle=sh.ask if sh.together else None):
            sh.run(sql)
        if sp.text.strip():
            sh.run(sp.text)
        sh.ask()
        sh.session.stdin.close()
        out = sh.session.stdout.read()
        sys.stdout.buffer.write(out)
        sys.stdout.buffer.flush()
        return sh.session.wait()


if __name__ == "__main__":
    code = main()
    sys.exit(code if code >= 0 else 128 - code)
