"""The options that every probe takes: --bin, --seed and, if it has them, --rounds."""
import argparse
import sys


def options(rounds=None, seed=1):
    ap = argparse.ArgumentParser(description=sys.modules["__main__"].__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default="./minidb")
    ap.add_argument("--seed", type=int, default=seed)
    if rounds:
        ap.add_argument("--rounds", type=int, default=rounds)
    ap.add_argument("--index", action="store_true", help=argparse.SUPPRESS)  # (probe_in_set.py)
    return ap.parse_args()
