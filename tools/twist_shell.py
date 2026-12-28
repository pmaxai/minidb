#!/usr/bin/env python3
"""A stand-in for `minidb --json` that does the same work in a roundabout way
(the answers must stay the same), for any probe or tests/run.py as --bin:

    MINIDB_TWIST=undo MINIDB_BIN=./minidb python3 tools/probe_changes.py --bin tools/twist_shell.py

  undo    every change is made, read (some queries from before run on it) and
          rolled back before it is made for good
  branch  now and then the work goes on in a new branch, and the branch left
          behind is changed: rows deleted, columns added
  view    tables in FROM become (SELECT * FROM table) in queries without rowid
  style   other spaces, comments and letter case between and in the keywords
MINIDB_TWIST may name several, with commas (default: undo).
MINIDB_TWIST_LOG=FILE: every statement as it was sent, to repeat a run.
(branch: not for scripts that ask for changes() or last_insert_rowid(), nor
for ones that open their file again.)
"""
import json
import os
import random
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cold_shell import SESSION, WORD, Splitter, statements  # noqa: E402
from param_shell import TOKEN  # noqa: E402

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BIN = os.environ.get("MINIDB_BIN") or os.path.join(ROOT, "minidb")
LOG = os.environ.get("MINIDB_TWIST_LOG")
TWISTS = (os.environ.get("MINIDB_TWIST") or "undo").split(",")
CHANGES = ("INSERT", "UPDATE", "DELETE", "REPLACE", "CREATE", "DROP", "ALTER", "WITH")
KEYWORDS = set("""SELECT FROM WHERE GROUP BY ORDER HAVING LIMIT OFFSET JOIN LEFT INNER OUTER ON AS AND OR NOT IN IS NULL BETWEEN LIKE UNION ALL
EXCEPT INTERSECT DISTINCT CASE WHEN THEN ELSE END WITH RECURSIVE INSERT INTO VALUES UPDATE SET DELETE CREATE TABLE INDEX UNIQUE PRIMARY KEY
EXISTS CAST COLLATE ASC DESC NULLS USING RETURNING CONFLICT DO NOTHING DEFAULT CHECK OVER PARTITION ROWS RANGE""".split())


def styled(sql, r):
    out = []
    toks = TOKEN.findall(sql)
    for i, tok in enumerate(toks):
        if not tok.strip() and r.random() < 0.4 and "--" not in "".join(out[-1:]):
            tok += r.choice(["\n", "  ", "\t", " /* c; 'x */ ", " -- a \"b;\n", "\r\n"])
        elif tok.upper() in KEYWORDS and r.random() < 0.5 and not (i and toks[i - 1] == "."):
            tok = r.choice([str.lower, str.upper, str.title])(tok)
        out.append(tok)
    return "".join(out)


def viewed(sql, tables, shape=lambda t: "SELECT * FROM " + t):
    """FROM t [AS a] becomes FROM (SELECT * FROM t) AS a."""
    if re.search(r"rowid|\boid\b|MATCH|rank|INDEXED|\bWITH\b", sql, re.I):
        return sql
    toks = TOKEN.findall(sql)
    words = [i for i, t in enumerate(toks) if t.strip() and not t.startswith("--") and not t.startswith("/*")]
    for n, i in enumerate(words):
        if n and toks[words[n - 1]].upper() in ("FROM", "JOIN") and toks[i].lower() in tables:
            after = toks[words[n + 1]] if n + 1 < len(words) else ";"
            named = after.upper() == "AS" or (re.fullmatch(r"[A-Za-z_]\w*", after) and after.upper() not in KEYWORDS | {"CROSS", "NATURAL", "FULL", "RIGHT", "WINDOW"})
            if after == ".":
                continue
            toks[i] = f"({shape(toks[i])})" + ("" if named else f" AS {toks[i]}")
    return "".join(toks)


class Shell:
    def __init__(self, args):
        self.p = subprocess.Popen([BIN, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.r = random.Random(len(args))
        self.depth, self.branches, self.branch = 0, 0, "main"
        self.tables, self.asked = set(), []
        self.branching = "branch" in TWISTS

    def see(self, text):
        self.branching = self.branching and not SESSION.search(text)

    def ask(self, sql):
        if LOG:
            with open(LOG, "a", errors="surrogateescape") as f:
                f.write(sql.rstrip().rstrip(";") + "\n;\n")
        self.p.stdin.write((sql.rstrip().rstrip(";") + "\n;\n").encode("utf-8", "surrogateescape"))
        self.p.stdin.flush()
        return self.p.stdout.readline()

    def undone(self, sql):
        """Makes the change, looks at it, takes it back; returns its answer."""
        self.ask("SAVEPOINT twist")
        line = self.ask(sql)
        for q in self.r.sample(self.asked, min(2, len(self.asked))):
            self.ask(q)
        self.ask("ROLLBACK TO twist")
        for q in self.r.sample(self.asked, min(1, len(self.asked))):
            self.ask(q)
        self.ask("RELEASE twist")
        return line

    def leave_branch(self):
        self.branches += 1
        new = f"twist{self.branches}"
        if b'"ok": true' not in self.ask(f"CREATE BRANCH {new}"):
            return
        for t in sorted(self.tables):
            self.r.random() < 0.7 and self.ask(f"DELETE FROM {t} WHERE rowid % 3 = {self.r.randint(0, 2)}")
            self.r.random() < 0.2 and self.ask(f"ALTER TABLE {t} ADD COLUMN twist{self.branches} DEFAULT 5")
        for q in self.r.sample(self.asked, min(2, len(self.asked))):
            self.ask(q)
        self.ask(f"USE BRANCH {new}")

    def run(self, sql):
        if not re.sub(r"--[^\n]*|/\*.*?\*/|[\s;]", "", sql, flags=re.S):
            return
        word = WORD.match(sql).group(1).upper()
        query = word in ("SELECT", "VALUES")
        plain = not SESSION.search(sql) and not re.search(r"\brandom", sql, re.I)
        text = sql
        if "view" in TWISTS and query:
            text = viewed(text, self.tables)
        if "style" in TWISTS and not re.search(r"\bVIRTUAL\b", sql, re.I):  # (a module gets its arguments as they are)
            text = styled(text, self.r)
        first = None
        if "undo" in TWISTS and word in CHANGES and plain and not re.match(r"\s*CREATE\s+BRANCH|\s*DROP\s+BRANCH", sql, re.I) \
                and not re.search(r"OR\s+ROLLBACK|AUTOINCREMENT", sql, re.I):
            first = self.undone(text)
        line = self.ask(text)
        ok = line.startswith(b'{"ok": true')
        if first is not None and first.startswith(b'{"ok": true') != ok:
            sys.stderr.write(f"twist_shell: another answer after the rollback: {sql[:300]!r} {first[:300]} {line[:300]}\n")
            line = b'{"ok": false, "error": {"code": "internal_error", "message": "twist_shell: another answer after the rollback"}}\n'
        sys.stdout.buffer.write(line)
        sys.stdout.buffer.flush()
        if not ok:
            return
        m = re.match(r"\s*CREATE\s+TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?([A-Za-z_]\w*)\s*(?:\(|AS)", sql, re.I)
        if m:
            self.tables.add(m.group(1).lower())
        m = re.match(r"\s*DROP\s+TABLE\s+(?:IF\s+EXISTS\s+)?([A-Za-z_]\w*)", sql, re.I) or re.match(r"\s*ALTER\s+TABLE\s+([A-Za-z_]\w*)\s+RENAME\s+TO", sql, re.I)
        if m:
            self.tables.discard(m.group(1).lower())
        if query and plain and len(line) < 20000:
            self.asked = self.asked[-19:] + [text]
        if word in ("BEGIN", "SAVEPOINT"):
            self.depth += 1
        elif word in ("COMMIT", "END") or (word == "ROLLBACK" and not re.search(r"\bTO\b", sql, re.I)):
            self.depth = 0
        elif word == "RELEASE":
            self.depth = max(self.depth - 1, 0)
        elif self.branching and not self.depth and word in CHANGES and self.r.random() < 0.15 and "BRANCH" not in sql.upper():
            self.leave_branch()


def main():
    args = sys.argv[1:]
    if "--json" not in args:
        os.execv(BIN, [BIN, *args])
    sh = Shell(args)
    sp = Splitter()
    for sql in statements(sp, sh.see):
        sh.run(sql)
    if sp.text.strip() and not sp.inside:
        sh.run(sp.text)
    elif sp.text.strip():  # (a string without its end)
        sh.p.stdin.write(sp.text.encode("utf-8", "surrogateescape"))
    sh.p.stdin.close()
    sys.stdout.buffer.write(sh.p.stdout.read())
    return sh.p.wait()


if __name__ == "__main__":
    code = main()
    sys.exit(code if code >= 0 else 128 - code)
