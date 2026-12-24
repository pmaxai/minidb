#!/usr/bin/env python3
"""tools/cold_shell.py with MINIDB_COLD_WRITES=1: a stand-in for
`minidb --json` in which every statement has a process of its own on the file,
and every transaction one from BEGIN to its end. (changes() and the like
stay with the session, which did not make the changes: 0.)"""
import os
import sys

os.environ["MINIDB_COLD_WRITES"] = "1"
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cold_shell  # noqa: E402

if __name__ == "__main__":
    code = cold_shell.main()
    sys.exit(code if code >= 0 else 128 - code)
