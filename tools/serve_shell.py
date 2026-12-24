#!/usr/bin/env python3
"""A stand-in for `minidb --json` that sends the statements to a server
(stage 16) of its own over several connections in turn: a table changed on
one connection is read on the next, with the server's shared copies and
indexes. A transaction stays on its connection, all changes on one if the
script asks for changes() or last_insert_rowid(); USE BRANCH and settings go
to all. Any probe can use it:

    MINIDB_BIN=./minidb python3 tools/probe_changes.py --bin tools/serve_shell.py

MINIDB_CONNECTIONS=N (default 3). MINIDB_ALL_AT_ONCE=1: every query goes to
all connections at the same time (races: a build of ./build.sh threads);
an answer the connections differ in is an error (rows equal in ORDER BY may
come in another order while one of them makes an index: the probe shows it).
"""
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cold_shell import SESSION, WORD, Splitter  # noqa: E402

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BIN = os.environ.get("MINIDB_BIN") or os.path.join(ROOT, "minidb")
NCONN = int(os.environ.get("MINIDB_CONNECTIONS") or 3)
ALL = os.environ.get("MINIDB_ALL_AT_ONCE") == "1"


class Shell:
    def __init__(self, path, tmp):
        sock = os.path.join(tmp, "s")
        self.p = subprocess.Popen([BIN, "serve", path, "--socket", sock], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
        self.conn = []
        for _ in range(NCONN):
            c = socket.socket(socket.AF_UNIX)
            for _ in range(2000):
                try:
                    c.connect(sock)
                    break
                except OSError:
                    time.sleep(0.005)
            self.conn.append(c.makefile("rwb"))
        self.k = 0  # the connection of the last statement
        self.depth = 0
        self.one = False  # changes go to connection 0 (as the script asks for changes() …)

    def ask(self, k, request):
        c = self.conn[k]
        c.write((json.dumps(request) + "\n").encode("utf-8", "surrogatepass"))
        c.flush()
        return c.readline()

    @staticmethod
    def in_any_order(line):
        # (one connection may still make an index while the others read the table: another order)
        x = json.loads(line)
        return json.dumps([x["ok"], sorted(json.dumps(r) for r in x.get("rows") or [])])

    def ask_all(self, request):
        """The same query on every connection at once: they make and read the
        same copies and indexes side by side, and must say the same."""
        text = (json.dumps(request) + "\n").encode("utf-8", "surrogatepass")
        for c in self.conn:
            c.write(text)
        for c in self.conn:
            c.flush()
        lines = [c.readline() for c in self.conn]
        if any(x != lines[0] for x in lines) and (b"ORDER BY" in text.upper() or len({self.in_any_order(x) for x in lines}) > 1):
            sys.stderr.write(f"serve_shell: the connections' answers differ: {request} {[x[:300] for x in lines]}\n")
            return b'{"ok": false, "error": {"code": "internal_error", "message": "serve_shell: the answers differ"}}\n'
        return lines[0]

    def run(self, sql):
        if not re.sub(r"--[^\n]*|/\*.*?\*/|[\s;]", "", sql, flags=re.S):
            return
        word = WORD.match(sql).group(1).upper()
        if self.one and (word not in ("SELECT", "VALUES", "WITH", "EXPLAIN", "PRAGMA") or SESSION.search(sql) or word == "WITH"):
            self.k = 0
        elif not self.depth:
            self.k = (self.k + 1) % NCONN
        if ALL and not self.depth and word in ("SELECT", "VALUES") and not SESSION.search(sql) and not re.search(r"\brandom", sql, re.I):
            line = self.ask_all({"sql": sql})
        else:
            line = self.ask(self.k, {"sql": sql})
        sys.stdout.buffer.write(line)
        sys.stdout.buffer.flush()
        if not line.startswith(b'{"ok": true'):
            return
        if word in ("BEGIN", "SAVEPOINT"):
            self.depth += 1
        elif word in ("COMMIT", "END") or (word == "ROLLBACK" and not re.search(r"\bTO\b", sql, re.I)):
            self.depth = 0
        elif word == "RELEASE":
            self.depth = max(self.depth - 1, 0)
        elif word == "USE" or (word in ("PRAGMA", "SET") and "=" in sql):
            for k in range(NCONN):
                if k != self.k:
                    self.ask(k, {"sql": sql})


def main():
    args = sys.argv[1:]
    if "--json" not in args or "--branch" in args:
        os.execv(BIN, [BIN, *args])
    paths = [a for a in args if not a.startswith("--")]
    with tempfile.TemporaryDirectory() as tmp:
        sh = Shell(os.path.abspath(paths[0]) if paths else os.path.join(tmp, "x.db"), tmp)
        sp = Splitter()
        text = sys.stdin.buffer.read().decode("utf-8", "surrogateescape")
        sh.one = bool(SESSION.search(text))
        for sql in sp.feed(text):
            sh.run(sql)
        if sp.text.strip():
            sh.run(sp.text)
        if sh.p.poll() is None:
            sh.p.terminate()
        code = sh.p.wait()
        if code:
            sys.stderr.write(f"serve_shell: the server ended with {code}\n")
        return code


if __name__ == "__main__":
    code = main()
    sys.exit(code if code >= 0 else 128 - code)
