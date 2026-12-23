#!/usr/bin/env python3
"""A stand-in for `minidb --json` that sends the statements to a server
(stage 16) of its own over several connections in turn: a table changed on
one connection is read on the next, with the server's shared copies and
indexes. A transaction stays on its connection, all changes on one if the
script asks for changes() or last_insert_rowid(); USE BRANCH and settings go
to all. Any probe can use it:

    MINIDB_BIN=./minidb python3 tools/probe_changes.py --bin tools/serve_shell.py

MINIDB_CONNECTIONS=N (default 3).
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

    def run(self, sql):
        if not re.sub(r"--[^\n]*|/\*.*?\*/|[\s;]", "", sql, flags=re.S):
            return
        word = WORD.match(sql).group(1).upper()
        if self.one and (word not in ("SELECT", "VALUES", "WITH", "EXPLAIN", "PRAGMA") or SESSION.search(sql) or word == "WITH"):
            self.k = 0
        elif not self.depth:
            self.k = (self.k + 1) % NCONN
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
        return sh.p.wait()


if __name__ == "__main__":
    code = main()
    sys.exit(code if code >= 0 else 128 - code)
