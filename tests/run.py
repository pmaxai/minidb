#!/usr/bin/env python3
"""minidb test runner. The test file format is described in tests/README.md.

Usage:
  python3 tests/run.py [PATH ...] [--quick] [--check] [-v] [--bin PROGRAM] [--jobs N]

PATH can be a test file or a folder; without PATH, all tests/stage*/ folders run.
The summary goes to standard output; details of every failure go to the log file
named in the summary.
"""
import argparse
import json
import math
import os
import queue
import random
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
OUT_DIR = os.path.join(tempfile.gettempdir(), "minidb-tests")
SANITIZER_PATTERNS = ("ERROR: AddressSanitizer", "ERROR: LeakSanitizer",
                      "runtime error:", "ERROR: UndefinedBehaviorSanitizer")


# ---------------------------------------------------------------- parsing

class Block:
    """One numbered item of a test file: a statement, a query or a directive."""

    def __init__(self, kind, header, line, sql=None, expected=None):
        self.kind = kind          # statement, query, database, reopen, size, describe, protocol,
                                  # session, kill, server, connect, disconnect
        self.header = header      # the header line, split into words
        self.line = line          # line number in the test file
        self.sql = sql            # SQL text (statement and query)
        self.expected = expected  # list of JSON lines (query) or JSON text (describe)
        self.opts = {}
        self.counted = (kind in ("statement", "query", "size", "describe") and not (
            kind == "size" and len(header) > 1 and header[1] == "mark")) or (
            kind == "server" and len(header) > 1 and header[1] in ("start", "stop", "refuses-listen"))


def parse_options(words):
    opts = {}
    for w in words:
        if "=" in w:
            k, v = w.split("=", 1)
            opts[k] = v
        else:
            opts[w] = True
    return opts


def parse_test_file(path):
    with open(path, encoding="utf-8") as f:
        lines = f.read().split("\n")
    blocks = []
    i = 0
    n = len(lines)
    while i < n:
        raw = lines[i]
        if not raw.strip() or raw.lstrip().startswith("#"):
            i += 1
            continue
        start = i + 1
        header_text = raw.strip()
        words = header_text.split()
        kind = words[0]
        i += 1
        if kind in ("statement", "query"):
            sql = []
            while i < n and lines[i].strip() and lines[i].strip() != "----":
                sql.append(lines[i])
                i += 1
            expected = []
            if kind == "query" and i < n and lines[i].strip() == "----":
                i += 1
                while i < n and lines[i].strip():
                    expected.append(lines[i])
                    i += 1
            if not sql:
                raise ValueError(f"{path}:{start}: block without SQL")
            b = Block(kind, words, start, "\n".join(sql), expected)
            if kind == "statement":
                hint = None
                if "hint~" in header_text:
                    header_text, hint = header_text.split("hint~", 1)
                    words = header_text.split()
                b.opts = parse_options(words[2:])
                b.opts["mode"] = words[1] if len(words) > 1 else "ok"
                if hint is not None:
                    b.opts["hint"] = hint.strip()
            else:
                names = contains = None
                if "contains~" in header_text:
                    header_text, contains = header_text.split("contains~", 1)
                    words = header_text.split()
                if "names=" in header_text:
                    header_text, names = header_text.split("names=", 1)
                    words = header_text.split()
                b.opts = parse_options(words[1:])
                if names is not None:
                    b.opts["names"] = names.strip()
                if contains is not None:
                    b.opts["contains"] = contains.strip()
            blocks.append(b)
        elif kind == "describe":
            body = []
            while i < n and lines[i].strip():
                body.append(lines[i])
                i += 1
            blocks.append(Block(kind, words, start, expected="\n".join(body)))
        elif kind in ("database", "reopen", "size", "protocol", "session", "kill", "server", "connect",
                      "disconnect"):
            b = Block(kind, words, start)
            b.opts = parse_options(words[1:])
            blocks.append(b)
        else:
            raise ValueError(f"{path}:{start}: unknown block '{kind}'")
    return blocks


# ---------------------------------------------------------------- comparing

def close(a, b, rel, absolute):
    if a == b:
        return True
    if isinstance(a, float) and isinstance(b, float) and math.isnan(a) and math.isnan(b):
        return True
    return abs(a - b) <= max(rel * max(abs(a), abs(b)), absolute)


def is_number(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def values_equal(exp, got, rel):
    if exp is None:
        return got is None
    if is_number(exp):
        if not is_number(got):
            return False
        if isinstance(exp, int) and isinstance(got, int):
            return exp == got
        return close(float(exp), float(got), rel, 1e-12 if rel < 1e-6 else rel / 10)
    if isinstance(exp, str):
        return isinstance(got, str) and exp == got
    if isinstance(exp, dict):
        if not isinstance(got, dict) or set(got) != set(exp):
            return False
        if "blob" in exp:
            return isinstance(got["blob"], str) and got["blob"].lower() == exp["blob"].lower()
        if "vector" in exp:
            ev, gv = exp["vector"], got["vector"]
            if not isinstance(gv, list) or len(ev) != len(gv) or not all(is_number(x) for x in gv):
                return False
            vrel = max(rel, 1e-5)
            return all(close(float(a), float(b), vrel, 1e-6) for a, b in zip(ev, gv))
    return exp == got


def sort_key(row):
    key = []
    for v in row if isinstance(row, list) else [row]:
        if v is None:
            key.append((0, ""))
        elif is_number(v):
            key.append((1, float("%.9g" % v)))
        elif isinstance(v, str):
            key.append((2, v))
        else:
            key.append((3, json.dumps(v, sort_keys=True)))
    return key


def cosine(a, b):
    dot = sum(x * y for x, y in zip(a, b))
    na = math.sqrt(sum(x * x for x in a))
    nb = math.sqrt(sum(y * y for y in b))
    if na == 0 or nb == 0:
        return 0.0
    return dot / (na * nb)


def short(value, limit=300):
    text = value if isinstance(value, str) else json.dumps(value, ensure_ascii=False)
    return text if len(text) <= limit else text[:limit] + " …"


# ---------------------------------------------------------------- running

class Result:
    def __init__(self, block, passed, reason="", got=None):
        self.block = block
        self.passed = passed
        self.reason = reason
        self.got = got


TOKEN = "test-token"
BUSY_MS = "200"


class Session:
    """A long-running engine process (stage 15) or a server connection (stage 16) that gets one
    statement or request at a time; each answer is read before the next is sent."""

    def __init__(self, cmd=None, env=None, address=None, errpath=None):
        self.line = 1         # line number of the next statement in this session's input
        self.proc = self.sock = None
        self.q = queue.Queue()
        self.dead = False
        if cmd:
            self.err = open(errpath, "wb")
            self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err,
                                         env=env)
            reader = self.proc.stdout
        else:
            family = socket.AF_UNIX if isinstance(address, str) else socket.AF_INET
            self.sock = socket.socket(family, socket.SOCK_STREAM)
            self.sock.settimeout(10)
            self.sock.connect(address)
            self.sock.settimeout(None)
            reader = self.sock.makefile("rb")
        threading.Thread(target=self._read, args=(reader,), daemon=True).start()

    def _read(self, reader):
        try:
            for raw in reader:
                self.q.put(raw)
        except (OSError, ValueError):
            pass
        self.q.put(None)

    def send(self, text):
        data = (text + "\n").encode("utf-8")
        try:
            if self.proc:
                self.proc.stdin.write(data)
                self.proc.stdin.flush()
            else:
                self.sock.sendall(data)
        except (OSError, ValueError):
            pass

    def recv(self, timeout):
        """The next non-empty answer line, None on timeout, or '' if the other side closed."""
        deadline = time.monotonic() + timeout
        while True:
            try:
                raw = self.q.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                return None
            if raw is None:
                self.dead = True
                return ""
            line = raw.decode("utf-8", "replace").strip()
            if line:
                return line

    def kill(self):
        self.dead = True
        if self.proc:
            try:
                self.proc.kill()
            except OSError:
                pass
            self.proc.wait()
        self.close()

    def close(self):
        if self.proc:
            try:
                self.proc.stdin.close()
            except (OSError, ValueError):
                pass
            try:
                self.proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
            self.err.close()
        if self.sock:
            try:
                self.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.sock.close()

    def stderr_text(self):
        if not self.proc:
            return ""
        try:
            if not self.err.closed:
                self.err.flush()
            with open(self.err.name, "rb") as f:
                return f.read().decode("utf-8", "replace")
        except OSError:
            return ""


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_server(binary, dbpath, env, extra=(), listen=False, timeout=30):
    """Start ./minidb serve; returns (process, ready answer or None, error text, tcp port)."""
    env = dict(env)
    port = None
    cmd = [binary, "serve", dbpath, *extra]
    if listen:
        port = free_port()
        cmd += ["--listen", f"127.0.0.1:{port}"]
        env["MINIDB_TOKEN"] = TOKEN
    err = open(dbpath + ".server-stderr", "wb")
    p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=err, env=env)
    lines = queue.Queue()
    threading.Thread(target=lambda: [lines.put(l) for l in p.stdout] + [lines.put(None)], daemon=True).start()
    try:
        raw = lines.get(timeout=timeout)
    except queue.Empty:
        raw = None
    if not raw:
        p.kill()
        p.wait()
        err.close()
        with open(dbpath + ".server-stderr", "rb") as f:
            tail = f.read()[-300:].decode("utf-8", "replace")
        return None, None, f"no ready line from the server (exit code {p.poll()}): {tail}", port
    try:
        ready = json.loads(raw.decode("utf-8", "replace"))
    except ValueError:
        ready = None
    return p, ready, "" if isinstance(ready, dict) and ready.get("ok") is True else f"bad ready line: {raw[:200]!r}", port


def stop_server(p, sock_path, timeout=10):
    """SIGTERM; returns an error text, or '' if it exited with 0 and removed its socket file."""
    p.send_signal(signal.SIGTERM)
    try:
        code = p.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
        return f"did not exit within {timeout} s of SIGTERM"
    if code != 0:
        return f"exit code {code} after SIGTERM"
    if os.path.exists(sock_path):
        return "the socket file is still there after SIGTERM"
    return ""


class FileRun:
    def __init__(self, path, binary, timeout, env):
        self.path = path
        self.dir = os.path.dirname(os.path.abspath(path))
        self.binary = binary
        self.timeout = timeout
        self.env = env
        self.results = []
        self.notes = []
        self.recall = []   # (result, value, threshold)
        self.cos = []      # (result, value, average threshold)
        self.tmp = None
        self.dbpath = None
        self.branch = None
        self.size_mark = None
        self.requests = False   # 'protocol requests': send JSON requests to ./minidb --requests
        self.sessions = {}      # name -> Session (engine processes and server connections)
        self.target = None      # name of the session that gets the next blocks, or None
        self.server = None      # (process, socket path, tcp port)

    def substitute(self, sql):
        return sql.replace("{dir}", self.dir)

    def run(self):
        try:
            blocks = parse_test_file(self.path)
        except (ValueError, UnicodeDecodeError) as e:
            self.results.append(Result(Block("statement", [], 0, ""), False, f"test file error: {e}"))
            return self
        self.tmp = tempfile.mkdtemp(prefix="minidb-test-")
        try:
            if any(b.kind in ("session", "server", "connect") for b in blocks):
                self.env = dict(self.env)
                self.env.setdefault("MINIDB_BUSY_TIMEOUT", BUSY_MS)
            segment = []
            for b in blocks:
                if b.kind in ("statement", "query"):
                    if self.target is None:
                        segment.append(b)
                    else:
                        self.run_segment(segment)
                        segment = []
                        self.run_interactive(b)
                    continue
                self.run_segment(segment)
                segment = []
                self.directive(b)
            self.run_segment(segment)
            self.finish_aggregates()
        except ValueError as e:
            self.results.append(Result(Block("statement", [], 0, ""), False, f"test file error: {e}"))
        finally:
            self.end_sessions()
            shutil.rmtree(self.tmp, ignore_errors=True)
        return self

    # -- directives

    def end_sessions(self):
        for s in self.sessions.values():
            err = s.stderr_text()
            s.close()
            if any(p in err for p in SANITIZER_PATTERNS):
                self.notes.append("memory error reported by a session:\n" + err[-3000:])
        self.sessions = {}
        self.target = None
        if self.server:
            p = self.server[0]
            if p.poll() is None:
                p.kill()
                p.wait()
            self.server = None

    def session_directive(self, b):
        words = b.header
        if b.kind == "session":
            name = words[1] if len(words) > 1 else "none"
            if name == "none":
                self.target = None
                return
            if name not in self.sessions:
                if not self.dbpath:
                    raise ValueError(f"{self.path}:{b.line}: 'session' needs 'database file' first")
                cmd = [self.binary, "--json"] + (["--branch", b.opts["branch"]] if b.opts.get("branch") else [])
                self.sessions[name] = Session(cmd + [self.dbpath], self.env,
                                              errpath=os.path.join(self.tmp, f"session-{name}.err"))
            self.target = name
        elif b.kind == "kill":
            s = self.sessions.get(words[1])
            if s:
                s.kill()
        elif b.kind == "disconnect":
            s = self.sessions.pop(words[1], None)
            if s:
                s.close()
            if self.target == words[1]:
                self.target = None
        elif b.kind == "connect":
            name = words[1]
            self.target = name
            if name in self.sessions:
                return
            try:
                if not self.server:
                    raise OSError("the server is not running")
                address = ("127.0.0.1", self.server[2]) if "tcp" in words[2:] else self.server[1]
                self.sessions[name] = Session(address=address)
            except OSError as e:
                self.notes.append(f"line {b.line}: connect {name} failed: {e}")
        elif b.kind == "server":
            what = words[1] if len(words) > 1 else ""
            if what == "start":
                if not self.dbpath:
                    raise ValueError(f"{self.path}:{b.line}: 'server start' needs 'database file' first")
                extra = []
                if b.opts.get("max"):
                    extra = ["--max-connections", b.opts["max"]]
                p, ready, err, port = start_server(self.binary, self.dbpath, self.env, extra, bool(b.opts.get("listen")),
                                                   timeout=self.timeout)
                if p:
                    self.server = (p, self.dbpath + ".sock", port)
                self.results.append(Result(b, not err, err))
            elif what == "stop":
                if not self.server:
                    self.results.append(Result(b, False, "the server is not running"))
                    return
                for name in [n for n, s in self.sessions.items() if s.sock]:
                    self.sessions.pop(name).close()
                if self.target and self.target not in self.sessions:
                    self.target = None
                err = stop_server(self.server[0], self.server[1])
                self.server = None
                self.results.append(Result(b, not err, err))
            elif what == "refuses-listen":
                env = {k: v for k, v in self.env.items() if k != "MINIDB_TOKEN"}
                cmd = [self.binary, "serve", self.dbpath or os.path.join(self.tmp, "nolisten.db"),
                       "--listen", f"127.0.0.1:{free_port()}"]
                try:
                    p = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, timeout=10, env=env)
                    ok = p.returncode != 0 and not p.stdout.strip()
                    why = "" if ok else f"exit code {p.returncode}, standard output {p.stdout[:100]!r}"
                except subprocess.TimeoutExpired:
                    ok, why = False, "it kept running"
                self.results.append(Result(b, ok, why and "--listen without MINIDB_TOKEN must be refused: " + why))

    def directive(self, b):
        if b.kind in ("session", "kill", "disconnect", "connect", "server"):
            return self.session_directive(b)
        if b.kind == "database":
            self.end_sessions()
            if b.opts.get("file"):
                self.dbpath = os.path.join(self.tmp, f"db{len(self.results)}.db")
            else:
                self.dbpath = None
            self.branch = None
        elif b.kind == "reopen":
            self.branch = b.opts.get("branch")
        elif b.kind == "size":
            size = self.db_size()
            if b.opts.get("mark"):
                self.size_mark = size
            else:
                words = b.header
                if len(words) > 2 and words[1] == "grow-at-most":
                    limit = int(words[2])
                else:
                    limit = int(b.opts.get("grow-at-most", "0"))
                grown = size - (self.size_mark or 0)
                ok = grown <= limit
                self.results.append(Result(b, ok, "" if ok else
                                           f"database files grew by {grown} bytes, allowed {limit}"))
        elif b.kind == "describe":
            self.describe(b)
        elif b.kind == "protocol":
            self.requests = bool(b.opts.get("requests"))

    def db_size(self):
        if not self.dbpath:
            return 0
        base = os.path.basename(self.dbpath)
        total = 0
        for name in os.listdir(os.path.dirname(self.dbpath)):
            if name.startswith(base):
                total += os.path.getsize(os.path.join(os.path.dirname(self.dbpath), name))
        return total

    def describe(self, b):
        if not self.dbpath:
            self.results.append(Result(b, False, "describe needs 'database file' first"))
            return
        try:
            p = subprocess.run([self.binary, "--describe", self.dbpath], capture_output=True,
                               timeout=self.timeout, env=self.env)
            got = json.loads(p.stdout.decode("utf-8", "replace"))
        except subprocess.TimeoutExpired:
            self.results.append(Result(b, False, "timeout"))
            return
        except ValueError:
            self.results.append(Result(b, False, "--describe did not print valid JSON"))
            return
        expected = json.loads(b.expected)
        ok, where = subset(expected, got, "")
        self.results.append(Result(b, ok, "" if ok else f"--describe differs at {where}", got))

    # -- statements and queries

    def run_interactive(self, b):
        s = self.sessions.get(self.target)
        if s is None:
            return self.fail(b, f"session or connection '{self.target}' is not available", None)
        if s.dead and s.q.empty():
            return self.fail(b, f"'{self.target}' has ended (killed, closed or crashed)", None)
        text = self.substitute(b.sql)
        if s.sock is not None:  # server connections speak the requests protocol
            if text.startswith("RAW "):
                text = text[4:].replace("\n", " ")
            else:
                try:
                    text = json.dumps(json.loads(text), ensure_ascii=False)
                except ValueError as e:
                    raise ValueError(f"{self.path}:{b.line}: request is not valid JSON: {e}")
        start = s.line
        s.line += text.count("\n") + 1
        s.send(text)
        line = s.recv(self.timeout)
        if line is None:
            return self.fail(b, f"no answer within {self.timeout:g} s", None)
        if line == "":
            why = "the program ended" if s.proc else "the server closed the connection"
            if s.proc and s.proc.poll() not in (None, 0):
                why += f" (exit code {s.proc.poll()})"
            return self.fail(b, f"no answer: {why}", None)
        try:
            got = json.loads(line)
        except ValueError:
            return self.fail(b, "answer is not valid JSON", line)
        if not isinstance(got, dict) or "ok" not in got:
            return self.fail(b, "answer is not a result object", got)
        self.check(b, got, start)

    def run_segment(self, blocks):
        if not blocks:
            return
        parts, starts, line = [], [], 1
        for b in blocks:
            sql = self.substitute(b.sql)
            if self.requests and not b.sql.startswith("RAW "):
                try:
                    sql = json.dumps(json.loads(sql), ensure_ascii=False)
                except ValueError as e:
                    raise ValueError(f"{self.path}:{b.line}: request is not valid JSON: {e}")
            elif self.requests:
                sql = sql[4:].replace("\n", " ")
            starts.append(line)
            parts.append(sql)
            line += sql.count("\n") + 1
        script = "\n".join(parts) + "\n"
        cmd = [self.binary, "--requests" if self.requests else "--json"]
        if self.branch:
            cmd += ["--branch", self.branch]
        if self.dbpath:
            cmd.append(self.dbpath)
        timed_out = False
        try:
            p = subprocess.run(cmd, input=script.encode("utf-8"), capture_output=True,
                               timeout=self.timeout, env=self.env)
            out, err, rc = p.stdout, p.stderr, p.returncode
        except subprocess.TimeoutExpired as e:
            out, err, rc, timed_out = e.stdout or b"", e.stderr or b"", None, True
        except OSError as e:
            for b in blocks:
                self.results.append(Result(b, False, f"cannot start {self.binary}: {e}"))
            return
        out = out.decode("utf-8", "replace")
        err = err.decode("utf-8", "replace")
        lines = [l for l in out.split("\n") if l.strip()]
        memory_error = any(p in err for p in SANITIZER_PATTERNS)
        if memory_error:
            self.notes.append(f"memory error reported (lines {blocks[0].line}-{blocks[-1].line}):\n"
                              + err[-3000:])
        if timed_out:
            self.notes.append(f"timeout after {self.timeout} s (lines {blocks[0].line}-{blocks[-1].line})")
        elif rc != 0:
            self.notes.append(f"program exited with code {rc} (lines {blocks[0].line}-{blocks[-1].line});"
                              f" end of its error output:\n{err[-1500:]}")
        if len(lines) != len(blocks) and not timed_out and rc == 0:
            self.notes.append(f"expected {len(blocks)} output lines, got {len(lines)}"
                              f" (lines {blocks[0].line}-{blocks[-1].line}); results may be misaligned")
        for idx, b in enumerate(blocks):
            if memory_error:
                self.results.append(Result(b, False, "memory error (see the notes for this file)"))
                continue
            if idx >= len(lines):
                why = "timeout" if timed_out else ("crash" if rc != 0 else "no output line")
                self.results.append(Result(b, False, f"no result: {why}"))
                continue
            if rc not in (0, None) and idx == len(lines) - 1:
                self.results.append(Result(b, False, f"program exited with code {rc}"))
                continue
            try:
                got = json.loads(lines[idx])
            except ValueError:
                self.results.append(Result(b, False, "output line is not valid JSON", lines[idx]))
                continue
            if not isinstance(got, dict) or "ok" not in got:
                self.results.append(Result(b, False, "output is not a result object", got))
                continue
            self.check(b, got, starts[idx])

    def check(self, b, got, start_line):
        if b.kind == "statement":
            mode = b.opts["mode"]
            if mode == "ok":
                if got.get("ok") is not True:
                    return self.fail(b, "expected success, got an error", got)
                if "changes" in b.opts and got.get("changes") != int(b.opts["changes"]):
                    return self.fail(b, f"expected changes={b.opts['changes']}", got)
                return self.ok(b)
            if got.get("ok") is not False:
                return self.fail(b, "expected an error, got success", got)
            err = got.get("error") if isinstance(got.get("error"), dict) else {}
            codes = [k for k, v in b.opts.items() if v is True and re.fullmatch(r"[a-z_]+", k)]
            if codes and err.get("code") != codes[0]:
                return self.fail(b, f"expected error code {codes[0]}", got)
            pos = [k for k in b.opts if k.startswith("@")]
            if pos:
                l, c = (int(x) for x in pos[0][1:].split(":"))
                want = (start_line + l - 1, c)
                if (err.get("line"), err.get("column")) != want:
                    return self.fail(b, f"expected error at line {want[0]}, column {want[1]}"
                                        f" of the whole input", got)
            if "hint" in b.opts and b.opts["hint"].lower() not in str(err.get("hint", "")).lower():
                return self.fail(b, f"hint should contain '{b.opts['hint']}'", got)
            return self.ok(b)

        # query
        if got.get("ok") is not True:
            return self.fail(b, "query failed", got)
        rows = got.get("rows")
        if not isinstance(rows, list):
            return self.fail(b, "result has no rows", got)
        try:
            expected = [json.loads(l) for l in b.expected]
        except ValueError as e:
            return self.fail(b, f"bad expected row in test file: {e}", got)
        if "contains" in b.opts:
            text = json.dumps(rows, ensure_ascii=False).lower()
            missing = [w for w in b.opts["contains"].split("|") if w.strip().lower() not in text]
            if missing:
                return self.fail(b, f"result should contain {missing}", got)
            return self.ok(b)
        if "names" in b.opts:
            want = b.opts["names"].split(",")
            if got.get("columns") != want:
                return self.fail(b, f"expected column names {want}", got)
        if "recall" in b.opts:
            exp_ids = {r[0] for r in expected}
            got_ids = [r[0] if isinstance(r, list) and r else r for r in rows]
            value = 1.0 if not exp_ids else len(exp_ids & set(map(hashable, got_ids))) / len(exp_ids)
            res = Result(b, True, "", got)
            self.results.append(res)
            self.recall.append((res, value, float(b.opts["recall"])))
            return None
        if "cos" in b.opts:
            if len(rows) != len(expected):
                return self.fail(b, f"expected {len(expected)} rows, got {len(rows)}", got)
            worst = 1.0
            for er, gr in zip(expected, rows):
                ev = er[0]["vector"]
                gv = gr[0].get("vector") if isinstance(gr, list) and gr and isinstance(gr[0], dict) else None
                if not isinstance(gv, list) or len(gv) != len(ev):
                    return self.fail(b, "expected a vector of the same size", got)
                worst = min(worst, cosine(ev, gv))
            res = Result(b, worst >= float(b.opts["cos"]),
                         "" if worst >= float(b.opts["cos"]) else
                         f"cosine similarity {worst:.5f} below {b.opts['cos']}", got)
            self.results.append(res)
            if "avg" in b.opts:
                self.cos.append((res, worst, float(b.opts["avg"])))
            return None
        rel = float(b.opts.get("tol", "1e-9"))
        if len(rows) != len(expected):
            return self.fail(b, f"expected {len(expected)} rows, got {len(rows)}", got)
        if not b.opts.get("ordered"):
            rows = sorted(rows, key=sort_key)
            expected = sorted(expected, key=sort_key)
        for er, gr in zip(expected, rows):
            if not isinstance(gr, list) or len(gr) != len(er):
                return self.fail(b, "row has the wrong number of columns", got)
            for ev, gv in zip(er, gr):
                if not values_equal(ev, gv, rel):
                    return self.fail(b, f"value differs: expected {short(ev, 80)}, got {short(gv, 80)}", got)
        return self.ok(b)

    def ok(self, b):
        self.results.append(Result(b, True))

    def fail(self, b, reason, got):
        self.results.append(Result(b, False, reason, got))

    def finish_aggregates(self):
        if self.recall:
            avg = sum(v for _, v, _ in self.recall) / len(self.recall)
            threshold = max(t for _, _, t in self.recall)
            if avg < threshold:
                for res, _, _ in self.recall:
                    res.passed = False
                    res.reason = f"average recall {avg:.3f} below {threshold}"
        if self.cos:
            avg = sum(v for _, v, _ in self.cos) / len(self.cos)
            threshold = max(t for _, _, t in self.cos)
            if avg < threshold:
                for res, _, _ in self.cos:
                    res.passed = False
                    res.reason = f"average cosine similarity {avg:.5f} below {threshold}"


class CrashRun:
    """A .crash file: write batches, kill the program at random moments, reopen and check.

    The file is JSON: {"mode": "autocommit" | "transactions", "rows": rows per batch,
    "kills": number of kill rounds, "seed": random seed}. Each round is one check: every
    batch whose result line was printed must be there in full, any other batch must be
    complete or absent, and in "transactions" mode a counter updated in the same
    transaction must equal the number of batches present.
    """

    def __init__(self, path, binary, timeout, env):
        self.path = path
        self.binary = binary
        self.timeout = timeout
        self.env = env
        self.results = []
        self.notes = []
        self.branch = None

    def substitute(self, sql):
        return sql

    def run(self):
        import random
        import signal
        import threading
        try:
            with open(self.path, encoding="utf-8") as f:
                cfg = json.load(f)
            mode, rows, kills = cfg["mode"], int(cfg["rows"]), int(cfg["kills"])
            rng = random.Random(cfg.get("seed", 1))
            self.branch = cfg.get("branch")
        except (OSError, ValueError, KeyError) as e:
            self.results.append(Result(Block("statement", [], 0, ""), False, f"crash file error: {e}"))
            return self
        tmp = tempfile.mkdtemp(prefix="minidb-crash-")
        db = os.path.join(tmp, "crash.db")
        try:
            setup = ("CREATE TABLE log (batch INTEGER, i INTEGER, payload TEXT);\n"
                     "CREATE TABLE counter (n INTEGER);\nINSERT INTO counter VALUES (0);\n")
            if self.branch:
                setup += f"CREATE BRANCH {self.branch};\n"
            ok, why, _ = self.simple(db, setup, 4 if self.branch else 3, branch=None)
            if not ok:
                for k in range(kills):
                    self.results.append(Result(self.round_block(k, mode, rows), False, f"setup failed: {why}"))
                return self
            next_batch = 1
            confirmed = set()
            for k in range(kills):
                block = self.round_block(k, mode, rows)
                statements = []  # (sql, batch it confirms or None)
                for b in range(next_batch, next_batch + 400):
                    values = ", ".join(f"({b}, {i}, 'p{b}-{i}')" for i in range(rows))
                    if mode == "transactions":
                        statements += [("BEGIN;", None), (f"INSERT INTO log VALUES {values};", None),
                                       ("UPDATE counter SET n = n + 1;", None), ("COMMIT;", b)]
                    else:
                        statements.append((f"INSERT INTO log VALUES {values};", b))
                target = rng.randint(1, 15)
                pause = rng.choice([0.0, 0.0, 0.0005, 0.002, 0.01])
                err_path = os.path.join(tmp, f"stderr{k}.txt")
                with open(err_path, "wb") as err_file:
                    p = subprocess.Popen(self.cmd(db), stdin=subprocess.PIPE,
                                         stdout=subprocess.PIPE, stderr=err_file, env=self.env)

                    def write_all():
                        try:
                            for sql, _ in statements:
                                p.stdin.write((sql + "\n").encode())
                            p.stdin.flush()
                            p.stdin.close()
                        except (BrokenPipeError, OSError, ValueError):
                            pass

                    writer = threading.Thread(target=write_all, daemon=True)
                    writer.start()
                    timer = threading.Timer(self.timeout, p.kill)
                    timer.start()
                    problem = None
                    done = 0
                    idx = 0
                    for raw in p.stdout:
                        line = raw.decode("utf-8", "replace").strip()
                        if not line:
                            continue
                        if idx >= len(statements):
                            break
                        sql, batch = statements[idx]
                        idx += 1
                        try:
                            got = json.loads(line)
                        except ValueError:
                            problem = f"output is not JSON: {short(line, 100)}"
                            break
                        if got.get("ok") is not True:
                            problem = f"workload statement failed: {short(sql, 80)} -> {short(got, 200)}"
                            break
                        if batch is not None:
                            confirmed.add(batch)
                            done += 1
                            if done >= target:
                                if pause:
                                    time.sleep(pause)
                                break
                    timer.cancel()
                    try:
                        p.send_signal(signal.SIGKILL)
                    except OSError:
                        pass
                    p.wait()
                    writer.join(timeout=5)
                    for stream in (p.stdin, p.stdout):
                        try:
                            stream.close()
                        except (BrokenPipeError, OSError, ValueError):
                            pass
                if problem is None and done < target:
                    problem = "the program stopped before the kill (timeout or crash)"
                if problem:
                    self.results.append(Result(block, False, problem))
                    break
                ok, why, present = self.verify(db, mode, rows, confirmed)
                self.results.append(Result(block, ok, why))
                if not ok:
                    break
                next_batch = max(present | {next_batch - 1}) + 1
                with open(err_path, encoding="utf-8", errors="replace") as f:
                    err = f.read()
                if any(pat in err for pat in SANITIZER_PATTERNS):
                    self.results[-1].passed = False
                    self.results[-1].reason = "memory error"
                    self.notes.append(f"memory error in round {k + 1}:\n{err[-3000:]}")
                    break
            while len(self.results) < kills:
                self.results.append(Result(self.round_block(len(self.results), mode, rows), False,
                                           "not run: an earlier round failed"))
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        return self

    def round_block(self, k, mode, rows):
        return Block("statement", ["crash"], k + 1,
                     f"-- crash round {k + 1} ({mode}, {rows} rows per batch)")

    def cmd(self, db, branch=""):
        branch = self.branch if branch == "" else branch
        return [self.binary, "--json"] + (["--branch", branch] if branch else []) + [db]

    def simple(self, db, script, expected_lines, branch=""):
        try:
            p = subprocess.run(self.cmd(db, branch), input=script.encode(), capture_output=True,
                               timeout=self.timeout, env=self.env)
        except subprocess.TimeoutExpired:
            return False, "timeout", []
        lines = [l for l in p.stdout.decode("utf-8", "replace").split("\n") if l.strip()]
        if p.returncode != 0:
            return False, f"exited with code {p.returncode}", lines
        if len(lines) != expected_lines:
            return False, f"expected {expected_lines} result lines, got {len(lines)}", lines
        try:
            parsed = [json.loads(l) for l in lines]
        except ValueError:
            return False, "output is not JSON", lines
        if not all(x.get("ok") is True for x in parsed):
            return False, f"a statement failed: {short(parsed, 300)}", parsed
        return True, "", parsed

    def verify(self, db, mode, rows, confirmed):
        script = ("SELECT batch, count(*), sum(i) FROM log GROUP BY batch;\n"
                  "SELECT count(*) FROM log WHERE payload <> ('p' || batch || '-' || i);\n"
                  "SELECT n FROM counter;\n")
        ok, why, parsed = self.simple(db, script, 3)
        if not ok:
            return False, f"reopening after the kill failed: {why}", set()
        groups = {r[0]: (r[1], r[2]) for r in parsed[0]["rows"]}
        present = set(groups)
        want_sum = rows * (rows - 1) // 2
        missing = sorted(confirmed - present)
        if missing:
            return False, f"confirmed batches lost after the kill: {missing[:10]}", present
        partial = sorted(b for b, (n, s) in groups.items() if n != rows or s != want_sum)
        if partial:
            return False, f"batches only partly stored (not atomic): {partial[:10]}", present
        if parsed[1]["rows"] != [[0]]:
            return False, f"rows with damaged values: {short(parsed[1]['rows'])}", present
        if mode == "transactions" and parsed[2]["rows"] != [[len(present)]]:
            return False, (f"counter is {short(parsed[2]['rows'])} but {len(present)} batches are stored"
                           " (a transaction was applied only in part)"), present
        if self.branch:
            ok, why, parsed = self.simple(db, "SELECT count(*) FROM log;\nSELECT n FROM counter;\n", 2, branch=None)
            if not ok:
                return False, f"reopening branch main after the kill failed: {why}", present
            if parsed[0]["rows"] != [[0]] or parsed[1]["rows"] != [[0]]:
                return False, f"changes on branch {self.branch} show on main: {short(parsed)}", present
        return True, "", present


class Client:
    """One engine process or server connection used by one thread of a .concurrent run."""

    def __init__(self, kind, binary, dbpath, env, tmp, server, name):
        self.kind, self.name = kind, name
        if kind == "process":
            self.s = Session([binary, "--json", dbpath], env, errpath=os.path.join(tmp, f"{name}.err"))
        else:
            self.s = Session(address=server)

    def ask(self, sql, timeout):
        self.s.send(json.dumps({"sql": sql}) if self.kind == "connection" else sql + ";")
        line = self.s.recv(timeout)
        if line is None:
            raise RuntimeError(f"{self.name}: no answer within {timeout:g} s to: {sql[:80]}")
        if line == "":
            raise RuntimeError(f"{self.name}: ended while running: {sql[:80]}")
        try:
            got = json.loads(line)
        except ValueError:
            raise RuntimeError(f"{self.name}: answer is not JSON: {line[:120]}")
        return got

    @staticmethod
    def code(got):
        err = got.get("error") if isinstance(got, dict) else None
        return err.get("code") if isinstance(err, dict) else None


class ConcurrentRun:
    """A .concurrent file: several processes or server connections (stages 15 and 16) work on one
    database file at the same time. The file is JSON:
      {"server": false, "writers": ["process", ...], "readers": ["process", ...], "accounts": 40,
       "transfers": 100, "seed": 1}
    Writers move money between accounts in transactions (retrying after database_busy or
    write_conflict); an extra client inserts rows outside transactions; readers check totals and
    snapshots. Then: reader latency while a write lock is held, the busy timeout, the lock of a
    killed (or disconnected) writer, and a final check that every confirmed commit is there.
    Each of these is one check."""

    CHECKS = ["confirmed commits are all there, and nothing else",
              "readers always saw the full total",
              "reads inside a transaction stay the same while others commit",
              "readers never got an error",
              "statements outside a transaction never got write_conflict",
              "a reader answers within 10 ms while another writer holds the lock",
              "a writer gets database_busy after its busy timeout",
              "the write lock is released when its holder dies or disconnects",
              "no crash or memory error",
              "a writer does not wait for a reader's open transaction"]

    def __init__(self, path, binary, timeout, env):
        self.path, self.binary, self.timeout = path, binary, timeout
        self.env = dict(env)
        self.results, self.notes = [], []
        self.server_proc = None

    def substitute(self, sql):
        return sql

    def block(self, i, text):
        return Block("statement", ["concurrent"], i + 1, f"-- {text}")

    def run(self):
        try:
            with open(self.path, encoding="utf-8") as f:
                cfg = json.load(f)
        except (OSError, ValueError) as e:
            self.results.append(Result(self.block(0, "file"), False, f"concurrent file error: {e}"))
            return self
        checks = list(self.CHECKS) + (["the server stops cleanly on SIGTERM"] if cfg.get("server") else [])
        outcome = {}
        tmp = tempfile.mkdtemp(prefix="minidb-conc-")
        clients = []
        try:
            self.execute(cfg, tmp, outcome, clients)
        except RuntimeError as e:
            self.notes.append(str(e))
            for c in checks:
                outcome.setdefault(c, (False, f"not finished: {str(e)[:200]}"))
        finally:
            for c in clients:
                err = c.s.stderr_text()
                if c.s.proc and c.s.proc.poll() is None:
                    c.s.close()
                if any(p in err for p in SANITIZER_PATTERNS):
                    outcome[self.CHECKS[8]] = (False, "memory error (see the notes)")
                    self.notes.append(err[-3000:])
            if self.server_proc and self.server_proc.poll() is None:
                self.server_proc.kill()
                self.server_proc.wait()
            try:
                with open(os.path.join(tmp, "db.db.server-stderr"), "rb") as f:
                    err = f.read().decode("utf-8", "replace")
                if any(p in err for p in SANITIZER_PATTERNS):
                    outcome[self.CHECKS[8]] = (False, "memory error in the server (see the notes)")
                    self.notes.append(err[-3000:])
            except OSError:
                pass
            shutil.rmtree(tmp, ignore_errors=True)
        for i, c in enumerate(checks):
            ok, why = outcome.get(c, (False, "not run"))
            self.results.append(Result(self.block(i, c), ok, "" if ok else f"{c}: {why}"))
        return self

    def execute(self, cfg, tmp, outcome, clients):
        rng = random.Random(cfg.get("seed", 1))
        n, transfers = int(cfg.get("accounts", 40)), int(cfg.get("transfers", 100))
        db = os.path.join(tmp, "db.db")
        env_patient = dict(self.env, MINIDB_BUSY_TIMEOUT="5000")
        env_impatient = dict(self.env, MINIDB_BUSY_TIMEOUT="300")
        self.server_proc = None
        setup = Session([self.binary, "--json", db], env_patient, errpath=os.path.join(tmp, "setup.err"))
        for sql in ["CREATE TABLE accounts (id INTEGER PRIMARY KEY, balance INTEGER NOT NULL);",
                    "CREATE TABLE log (id INTEGER PRIMARY KEY, writer INTEGER, seq INTEGER, amount INTEGER);",
                    "INSERT INTO accounts VALUES " + ", ".join(f"({i}, 1000)" for i in range(1, n + 1)) + ";"]:
            setup.send(sql)
            line = setup.recv(self.timeout)
            if not line or json.loads(line).get("ok") is not True:
                raise RuntimeError(f"setup failed: {line}")
        setup.close()
        address = None
        if cfg.get("server"):
            p, ready, err, _ = start_server(self.binary, db, env_patient, timeout=self.timeout)
            if err:
                raise RuntimeError(f"server did not start: {err}")
            self.server_proc, address = p, db + ".sock"

        def client(kind, name, env=env_patient):
            c = Client(kind, self.binary, db, env, tmp, address, name)
            clients.append(c)
            return c

        total = 1000 * n
        writers = [client(k, f"writer{i}") for i, k in enumerate(cfg.get("writers", ["process"] * 3))]
        readers = [client(k, f"reader{i}") for i, k in enumerate(cfg.get("readers", ["process"] * 2))]
        auto = client(cfg.get("writers", ["process"])[0], "autocommit")
        confirmed, lock = set(), threading.Lock()
        problems = {c: [] for c in self.CHECKS}
        done = threading.Event()
        T = self.timeout

        def writer(w, c):
            for seq in range(transfers):
                a, b = rng.sample(range(1, n + 1), 2)
                x = rng.randint(1, 50)
                for attempt in range(300):
                    c.ask("BEGIN", T)
                    steps = [f"SELECT balance FROM accounts WHERE id = {a}",
                             f"UPDATE accounts SET balance = balance - {x} WHERE id = {a}",
                             f"UPDATE accounts SET balance = balance + {x} WHERE id = {b}",
                             f"INSERT INTO log (writer, seq, amount) VALUES ({w}, {seq}, {x})",
                             "COMMIT"]
                    failed = None
                    for sql in steps:
                        got = c.ask(sql, T)
                        if got.get("ok") is not True:
                            failed = Client.code(got)
                            break
                    if failed is None:
                        with lock:
                            confirmed.add((w, seq))
                        break
                    c.ask("ROLLBACK", T)
                    if failed not in ("database_busy", "write_conflict"):
                        problems[self.CHECKS[0]].append(f"writer {w}: unexpected error {failed}")
                        break
                    time.sleep(rng.random() * 0.01)
                else:
                    problems[self.CHECKS[0]].append(f"writer {w}: gave up after 300 attempts")

        def autocommit():
            seq = 0
            while not done.is_set():
                got = auto.ask(f"INSERT INTO log (writer, seq, amount) VALUES (99, {seq}, 0)", T)
                if got.get("ok") is True:
                    with lock:
                        confirmed.add((99, seq))
                    seq += 1
                elif Client.code(got) == "write_conflict":
                    problems[self.CHECKS[4]].append("an INSERT outside a transaction got write_conflict")
                elif Client.code(got) != "database_busy":
                    problems[self.CHECKS[0]].append(f"autocommit insert: {Client.code(got)}")
                time.sleep(0.002)

        def reader(r, c):
            i = 0
            while not done.is_set():
                i += 1
                got = c.ask("SELECT sum(balance), count(*) FROM accounts", T)
                if got.get("ok") is not True:
                    problems[self.CHECKS[3]].append(f"reader {r}: {Client.code(got)}")
                elif got.get("rows") != [[total, n]]:
                    problems[self.CHECKS[1]].append(f"reader {r} saw {got.get('rows')}, expected {[[total, n]]}")
                if i % 4 == 0:
                    answers = [c.ask(q, T) for q in ["BEGIN", "SELECT count(*), max(id) FROM log",
                                                      "SELECT sum(balance) FROM accounts"]]
                    time.sleep(0.02)
                    answers += [c.ask(q, T) for q in ["SELECT count(*), max(id) FROM log",
                                                       "SELECT sum(balance) FROM accounts", "COMMIT"]]
                    if not all(a.get("ok") is True for a in answers):
                        problems[self.CHECKS[3]].append(f"reader {r}: {[Client.code(a) for a in answers]}")
                        c.ask("ROLLBACK", T)
                    elif answers[1].get("rows") != answers[3].get("rows"):
                        problems[self.CHECKS[2]].append(f"reader {r}: log count changed inside one transaction: "
                                                        f"{answers[1].get('rows')} then {answers[3].get('rows')}")

        failures = []

        def guard(fn, *a):
            try:
                fn(*a)
            except Exception as e:  # noqa: BLE001
                failures.append(str(e))
                done.set()

        threads = [threading.Thread(target=guard, args=(writer, w, c)) for w, c in enumerate(writers)]
        others = [threading.Thread(target=guard, args=(reader, r, c)) for r, c in enumerate(readers)]
        others.append(threading.Thread(target=guard, args=(autocommit,)))
        for t in threads + others:
            t.start()
        for t in threads:
            t.join()
        done.set()
        for t in others:
            t.join()
        if failures:
            raise RuntimeError(failures[0])

        # A writer holds the lock: readers answer at once, an impatient writer gets database_busy.
        holder = writers[0]
        holder.ask("BEGIN", T)
        got = holder.ask("UPDATE accounts SET balance = balance WHERE id = 1", T)
        if got.get("ok") is not True:
            raise RuntimeError(f"could not take the write lock: {got}")
        times = []
        for k in range(60):
            t0 = time.perf_counter()
            got = readers[0].ask(f"SELECT balance FROM accounts WHERE id = {1 + k % n}", T)
            times.append(time.perf_counter() - t0)
            if got.get("ok") is not True:
                problems[self.CHECKS[3]].append(f"lookup during a write: {Client.code(got)}")
        times.sort()
        p95 = times[int(0.95 * (len(times) - 1))]
        if p95 > 0.010:
            problems[self.CHECKS[5]].append(f"95% of lookups took up to {p95 * 1000:.1f} ms")
        impatient = client("process", "impatient", env_impatient)
        t0 = time.perf_counter()
        got = impatient.ask("UPDATE accounts SET balance = balance WHERE id = 2", T)
        waited = time.perf_counter() - t0
        if Client.code(got) != "database_busy":
            problems[self.CHECKS[6]].append(f"expected database_busy, got {got}")
        elif not 0.2 <= waited <= 3.0:
            problems[self.CHECKS[6]].append(f"database_busy came after {waited:.2f} s (MINIDB_BUSY_TIMEOUT=300)")
        holder.ask("ROLLBACK", T)

        # A reader keeps a transaction open: writers go on without waiting.
        readers[0].ask("BEGIN", T)
        readers[0].ask("SELECT sum(balance) FROM accounts", T)
        t0 = time.perf_counter()
        got = impatient.ask("UPDATE accounts SET balance = balance WHERE id = 5", T)
        waited = time.perf_counter() - t0
        if got.get("ok") is not True:
            problems[self.CHECKS[9]].append(f"a write while a reader's transaction was open got {Client.code(got)}")
        elif waited > 0.15:
            problems[self.CHECKS[9]].append(f"the write waited {waited:.2f} s for the reader")
        readers[0].ask("COMMIT", T)

        # The holder of the write lock dies (or disconnects): its changes vanish, the lock is free.
        victim = client(cfg.get("writers", ["process"])[0], "victim")
        victim.ask("BEGIN", T)
        got = victim.ask("UPDATE accounts SET balance = balance + 1000000 WHERE id = 3", T)
        if got.get("ok") is not True:
            raise RuntimeError(f"victim could not write: {got}")
        victim.s.kill()
        t0 = time.perf_counter()
        got = impatient.ask("UPDATE accounts SET balance = balance WHERE id = 4", T)
        for _ in range(10):
            if Client.code(got) != "database_busy" or time.perf_counter() - t0 > 3:
                break
            got = impatient.ask("UPDATE accounts SET balance = balance WHERE id = 4", T)
        if got.get("ok") is not True:
            problems[self.CHECKS[7]].append(f"a write after the holder ended got {Client.code(got)}")

        # Final state, read by a new process.
        check = client("process", "final")
        got1 = check.ask("SELECT sum(balance), count(*) FROM accounts", T)
        got2 = check.ask("SELECT writer, seq FROM log", T)
        if got1.get("rows") != [[total, n]]:
            problems[self.CHECKS[0]].append(f"final totals {got1.get('rows')}, expected {[[total, n]]}")
        have = {tuple(r) for r in got2.get("rows", [])}
        if have != confirmed:
            lost, extra = sorted(confirmed - have)[:5], sorted(have - confirmed)[:5]
            problems[self.CHECKS[0]].append(f"{len(confirmed - have)} confirmed commits missing {lost}, "
                                            f"{len(have - confirmed)} unconfirmed present {extra}")
        for c in clients:
            if c.kind == "process" and c.s.proc.poll() is None:
                c.s.close()
                if c.s.proc.returncode not in (0, None) and c.name != "victim":
                    problems[self.CHECKS[8]].append(f"{c.name} exited with code {c.s.proc.returncode}")
        if self.server_proc:
            for c in clients:
                if c.kind == "connection":
                    c.s.close()
            err = stop_server(self.server_proc, db + ".sock")
            outcome["the server stops cleanly on SIGTERM"] = (not err, err)
        for c in self.CHECKS:
            outcome[c] = (not problems[c], "; ".join(problems[c][:3]))
        self.notes.append(f"{len(confirmed)} commits confirmed")


def hashable(v):
    return json.dumps(v, sort_keys=True) if isinstance(v, (dict, list)) else v


def subset(expected, got, where):
    if isinstance(expected, dict):
        if not isinstance(got, dict):
            return False, where or "top level"
        for k, v in expected.items():
            if k not in got:
                return False, f"{where}.{k} (missing)"
            ok, w = subset(v, got[k], f"{where}.{k}")
            if not ok:
                return False, w
        return True, ""
    if isinstance(expected, list):
        if not isinstance(got, list) or len(got) != len(expected):
            return False, where
        for i, (e, g) in enumerate(zip(expected, got)):
            ok, w = subset(e, g, f"{where}[{i}]")
            if not ok:
                return False, w
        return True, ""
    if is_number(expected):
        return (is_number(got) and close(float(expected), float(got), 1e-9, 1e-12)), where
    return expected == got, where


# ---------------------------------------------------------------- main

def stage_of(path):
    rel = os.path.relpath(os.path.abspath(path), HERE)
    first = rel.split(os.sep)[0]
    return first if first.startswith("stage") else "other"


def stage_sort_key(name):
    m = re.match(r"stage(\d+)", name)
    return (0, int(m.group(1))) if m else (1, name)


def find_tests(paths, quick):
    files = []
    if not paths:
        paths = [os.path.join(HERE, d) for d in os.listdir(HERE)
                 if d.startswith("stage") and os.path.isdir(os.path.join(HERE, d))]
    for p in paths:
        if os.path.isdir(p):
            found = []
            for root, _, names in os.walk(p):
                found += [os.path.join(root, n) for n in names if n.endswith((".test", ".crash", ".concurrent"))]
            found.sort()
            if quick:
                by_stage = {}
                for f in found:
                    by_stage.setdefault(stage_of(f), []).append(f)
                found = [f for group in by_stage.values() for i, f in enumerate(group) if i % 4 == 0]
            files += found
        elif os.path.isfile(p):
            files.append(p)
        else:
            print(f"no such test file or folder: {p}", file=sys.stderr)
            sys.exit(2)
    return sorted(set(files))


def main():
    ap = argparse.ArgumentParser(description="Run minidb tests.")
    ap.add_argument("paths", nargs="*", help="test files or folders (default: all stages)")
    ap.add_argument("--quick", action="store_true", help="run about a quarter of the files")
    ap.add_argument("--check", action="store_true", help="use the checking build ./minidb-check")
    ap.add_argument("-v", "--verbose", action="store_true", help="show the first failures in detail")
    ap.add_argument("--bin", help="program to test (default ./minidb or ./minidb-check)")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2, help="files run in parallel")
    ap.add_argument("--timeout", type=float, help="seconds per program run (default 60, 240 with --check)")
    args = ap.parse_args()

    binary = args.bin or os.path.join(REPO, "minidb-check" if args.check else "minidb")
    binary = os.path.abspath(binary)
    if not os.path.isfile(binary) or not os.access(binary, os.X_OK):
        print(f"{binary} not found or not executable; build it first"
              f" ({'./build.sh check' if args.check else './build.sh'}).", file=sys.stderr)
        sys.exit(2)
    timeout = args.timeout or (240.0 if args.check else 60.0)
    env = dict(os.environ)
    env.setdefault("ASAN_OPTIONS", "detect_leaks=1")
    env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1")

    files = find_tests(args.paths, args.quick)
    if not files:
        print("no test files found")
        sys.exit(2)
    t0 = time.time()
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        runs = list(pool.map(lambda f: (CrashRun if f.endswith('.crash') else ConcurrentRun
                                        if f.endswith('.concurrent') else FileRun)(f, binary, timeout, env).run(),
                             files))
    elapsed = time.time() - t0

    stages = {}
    failures = []
    for r in runs:
        st = stages.setdefault(stage_of(r.path), [0, 0])
        for res in r.results:
            if not res.block.counted:
                continue
            st[1] += 1
            if res.passed:
                st[0] += 1
            else:
                failures.append((r, res))

    os.makedirs(OUT_DIR, exist_ok=True)
    log_path = os.path.join(OUT_DIR, "last-run.log")
    with open(log_path, "w", encoding="utf-8") as log:
        for r in runs:
            for note in r.notes:
                log.write(f"NOTE {os.path.relpath(r.path, REPO)}: {note}\n\n")
        for r, res in failures:
            log.write(format_failure(r, res) + "\n")
    summary = {"build": "check" if args.check else "fast", "quick": args.quick,
               "seconds": round(elapsed, 1),
               "stages": {k: {"passed": v[0], "total": v[1]} for k, v in stages.items()}}
    with open(os.path.join(OUT_DIR, "summary.json"), "w") as f:
        json.dump(summary, f, indent=1)

    title = f"minidb tests ({'checking' if args.check else 'fast'} build{', quick' if args.quick else ''})"
    print(title)
    total_pass = total = 0
    for name in sorted(stages, key=stage_sort_key):
        p, t = stages[name]
        total_pass += p
        total += t
        print(f"  {name:<8} {p:>6}/{t:<6} {100.0 * p / t if t else 0:6.1f}%")
    print(f"  {'total':<8} {total_pass:>6}/{total:<6} {100.0 * total_pass / total if total else 0:6.1f}%"
          f"   ({elapsed:.1f} s)")
    crashed = sum(1 for r in runs if any(("exited with code" in n or "memory error" in n) for n in r.notes))
    if crashed:
        print(f"  {crashed} file(s) with a crash or memory error: see NOTE lines in the log")
    if failures:
        print(f"  {len(failures)} failures; details: {log_path}")
        if args.verbose:
            print()
            for r, res in failures[:5]:
                print(format_failure(r, res))
    sys.exit(0 if not failures else 1)


def format_failure(r, res):
    b = res.block
    where = f"{os.path.relpath(r.path, REPO)}:{b.line}"
    lines = [f"FAIL {where}: {res.reason}"]
    if b.sql:
        sql_lines = r.substitute(b.sql).split("\n")
        lines += ["  sql:      " + l for l in sql_lines[:6]]
        if len(sql_lines) > 6:
            lines.append(f"  sql:      … ({len(sql_lines) - 6} more lines)")
    if b.expected and b.kind == "query":
        lines += ["  expected: " + short(l, 200) for l in b.expected[:6]]
        if len(b.expected) > 6:
            lines.append(f"  expected: … ({len(b.expected) - 6} more rows)")
    if res.got is not None:
        lines.append("  got:      " + short(res.got, 600))
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    main()
