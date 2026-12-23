#!/usr/bin/env python3
"""A stand-in for `minidb --json` that sends every statement as a request
(stage 12) whose numbers and strings are parameters: SELECT … WHERE a = 5
becomes … WHERE a = ? with [5]. Queries go prepared and run twice, first
with other values, so that a plan made for one set of values meets another;
of the statements that change data every second one goes prepared.
Any probe that compares rows can use it (the names of columns differ):

    MINIDB_BIN=./minidb python3 tools/probe_nested.py --bin tools/param_shell.py

MINIDB_PARAM_TWICE=0: each only once, not prepared.
"""
import json
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cold_shell import WORD, Splitter  # noqa: E402

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BIN = os.environ.get("MINIDB_BIN") or os.path.join(ROOT, "minidb")
TWICE = os.environ.get("MINIDB_PARAM_TWICE") != "0"
TOKEN = re.compile(r"""--[^\n]*|/\*.*?(?:\*/|$)|[xX]'[^']*'|'(?:[^']|'')*'|"(?:[^"]|"")*"|`[^`]*`|\[[^\]]*\]
                   |0[xX][0-9a-fA-F]+|(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?|[A-Za-z_\u0080-\U0010ffff][\w$]*|\s+|.""", re.S | re.X)
END_OF_LIST = {"LIMIT", "HAVING", "WINDOW", "UNION", "EXCEPT", "INTERSECT", "ORDER", "WHERE", "SELECT", "FROM", "ROWS", "RANGE", "GROUPS"}


def with_params(sql):
    out, params = [], []
    lists, depth, before = [], 0, ""  # (depths of open ORDER BY / GROUP BY lists: a number there is a place)
    for tok in TOKEN.findall(sql):
        if not tok.strip() or tok.startswith("--") or tok.startswith("/*"):
            out.append(tok)
            continue
        up = tok.upper()
        if tok == "(":
            depth += 1
        elif tok == ")":
            depth -= 1
            while lists and lists[-1] > depth:
                lists.pop()
        elif up == "BY":
            lists.append(depth)
        elif up in END_OF_LIST and lists and lists[-1] == depth:
            lists.pop()
        keep = (lists and lists[-1] == depth and before in ("BY", ",")) or before in ("AS", "ROWS", "RANGE", "GROUPS", "ESCAPE", "COLLATE")
        if tok[0] == "'" and len(tok) > 1 and not keep:
            params.append(tok[1:-1].replace("''", "'"))
            out.append("?")
        elif re.fullmatch(r"\d+", tok) and int(tok) < 1 << 63 and not keep and not (before == "(" and out and in_type(out)):
            params.append(int(tok))
            out.append("?")
        elif re.fullmatch(r"(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?", tok) and not re.fullmatch(r"\d+", tok) and not keep and float(tok) < 1e308:
            params.append(float(tok))
            out.append("?")
        else:
            out.append(tok)
        before = up
    return "".join(out), params


def in_type(out):
    """CAST(x AS DECIMAL( …: the number belongs to a type's name."""
    words = [t for t in out if t.strip()]
    return len(words) >= 3 and words[-1] == "(" and words[-3].upper() == "AS"


def other(v, k):
    if isinstance(v, str):
        return [v + "x", "", v[:1]][k % 3]
    return [v + 1, 0 * v, -v][k % 3]


class Shell:
    def __init__(self, args):
        self.p = subprocess.Popen([BIN, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.k = 0

    def ask(self, request):
        self.p.stdin.write((json.dumps(request) + "\n").encode("utf-8", "surrogatepass"))
        self.p.stdin.flush()
        return self.p.stdout.readline()

    def run(self, sql):
        if not re.sub(r"--[^\n]*|/\*.*?\*/|[\s;]", "", sql, flags=re.S):
            return
        word = WORD.match(sql).group(1).upper()
        if word not in ("SELECT", "WITH", "VALUES", "INSERT", "REPLACE", "UPDATE", "DELETE"):
            line = self.ask({"sql": sql})
        else:
            text, params = with_params(sql)
            if len(params) > 32000:  # (32766 are the most)
                text, params = sql, []
            query = word in ("SELECT", "VALUES") or (word == "WITH" and not re.search(r"\b(INSERT|UPDATE|DELETE|REPLACE)\b", re.sub(r"'[^']*'", "", sql), re.I))
            query = query and not re.search(r"\b(random|changes|randomblob)\b", sql, re.I)
            self.k += 1
            if not TWICE or (not query and self.k % 2):
                line = self.ask({"sql": text, "params": params})
            else:
                made = self.ask({"prepare": "q", "sql": text})
                if b'"ok": true' in made[:20]:
                    if query and params:
                        self.ask({"run": "q", "params": [other(v, self.k + i) for i, v in enumerate(params)]})
                    line = self.ask({"run": "q", "params": params})
                    self.ask({"close": "q"})
                else:
                    line = made
        sys.stdout.buffer.write(line)
        sys.stdout.buffer.flush()


def main():
    args = sys.argv[1:]
    if "--json" not in args:
        os.execv(BIN, [BIN, *args])
    sh = Shell(["--requests" if a == "--json" else a for a in args])
    sp = Splitter()
    for sql in sp.feed(sys.stdin.buffer.read().decode("utf-8", "surrogateescape")):
        sh.run(sql)
    if sp.text.strip():
        sh.run(sp.text)
    sh.p.stdin.close()
    return sh.p.wait()


if __name__ == "__main__":
    code = main()
    sys.exit(code if code >= 0 else 128 - code)
