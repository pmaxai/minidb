#!/usr/bin/env python3
"""Compares the C WordPiece tokenizer with a Python reference on random text.

The reference follows the Hugging Face `tokenizers` BertNormalizer (clean
text, CJK spacing, NFD + drop Mn, per-character lowercase), the
BertPreTokenizer (split on White_Space, isolate ASCII punctuation and P*)
and WordPiece, using Python's unicodedata. It builds tools/tok_driver.c (with src/, no sanitizers) into
build/tok_driver first:
    python3 tools/tokdiff.py [MODEL_DIR] [SEED] [COUNT]
"""
import json
import random
import os
import subprocess
import sys
import unicodedata

WS = {0x9, 0xA, 0xB, 0xC, 0xD, 0x20, 0x85, 0xA0, 0x1680, 0x2028, 0x2029, 0x202F, 0x205F, 0x3000}
WS |= set(range(0x2000, 0x200B))


def is_cjk(c):
    return any(a <= c <= b for a, b in [(0x4E00, 0x9FFF), (0x3400, 0x4DBF), (0x20000, 0x2A6DF),
                                         (0x2A700, 0x2B73F), (0x2B740, 0x2B81F), (0x2B820, 0x2CEAF),
                                         (0xF900, 0xFAFF), (0x2F800, 0x2FA1F)])


def is_punct(ch):
    c = ord(ch)
    if c < 0x80:
        return 33 <= c <= 47 or 58 <= c <= 64 or 91 <= c <= 96 or 123 <= c <= 126
    return unicodedata.category(ch)[0] == "P"


def normalize(text):
    out = []
    for ch in text:
        c = ord(ch)
        if c == 0 or c == 0xFFFD or (unicodedata.category(ch)[0] == "C" and ch not in "\t\n\r"):
            continue
        if ch in "\t\n\r" or c in WS:
            ch = " "
        out.append(" " + ch + " " if is_cjk(ord(ch)) else ch)
    text = unicodedata.normalize("NFD", "".join(out))
    text = "".join(c for c in text if unicodedata.category(c) != "Mn")
    return "".join(c.lower() for c in text)


def words(text):
    cur = []
    for ch in text:
        if ord(ch) in WS:
            if cur:
                yield "".join(cur)
            cur = []
        elif is_punct(ch):
            if cur:
                yield "".join(cur)
            cur = []
            yield ch
        else:
            cur.append(ch)
    if cur:
        yield "".join(cur)


def wordpiece(word, vocab, unk, maxc=100):
    if len(word) > maxc:
        return [unk]
    out, start = [], 0
    while start < len(word):
        end, hit = len(word), None
        while end > start:
            piece = ("##" if start else "") + word[start:end]
            if piece in vocab:
                hit = vocab[piece]
                break
            end -= 1
        if hit is None:
            return [unk]
        out.append(hit)
        start = end
    return out


def reference(text, vocab, unk, added=None):
    """added: {content: id} of the added tokens matched on the raw text
    (normalized false): split off first, leftmost-longest, as tokenizers'
    AddedVocabulary."""
    ids = []
    added = added or {}
    seg_start, i = 0, 0
    pieces = []
    while i < len(text):
        hit = max((c for c in added if text.startswith(c, i)), key=len, default=None)
        if hit:
            pieces.append(text[seg_start:i])
            pieces.append(added[hit])
            i += len(hit)
            seg_start = i
        else:
            i += 1
    pieces.append(text[seg_start:])
    for p in pieces:
        if isinstance(p, int):
            ids.append(p)
            continue
        for w in words(normalize(p)):
            ids.extend(wordpiece(w, vocab, unk))
    return ids


def random_text(rng, toks):
    parts = []
    pools = [
        lambda: rng.choice(toks),
        lambda: rng.choice(toks).capitalize(),
        lambda: rng.choice(",.;:!?'\"()[]{}-_$+<=>^`|~#%&*/@\\"),
        lambda: " ",
        lambda: rng.choice("ÀÉÎÕÜàéîõüçñßøåæœ"),
        lambda: rng.choice("ΑΒΓαβγΣσςДЖЯджя"),
        lambda: rng.choice("中文字的是日本語한국어가나다"),
        lambda: rng.choice(["\u0301", "\u0308", "\u20dd", "\u0903", "\u200b", "\u00a0", "\u2028", "\u3000",
                            "\t", "\u00ad", "\ufeff", "\U0001F600", "\u2019", "\u3001", "\uff01", "\u0130",
                            "\u1e9e", "\ufb01", "\u2160", "\u00bd", "\u0085", "\u000b", "\uf900", "\x7f"]),
        lambda: "".join(rng.choice("abcdefghijklmnopqrstuvwxyz") for _ in range(rng.randint(1, 120))),
        lambda: rng.choice(["[CLS]", "[SEP]", "[MASK]", "[UNK]", "[PAD]", "[mask]", "[CLS", "[[SEP]]", "x[MASK]y"]),
    ]
    for _ in range(rng.randint(1, 30)):
        parts.append(rng.choice(pools)())
        if rng.random() < 0.5:
            parts.append(" ")
    return "".join(parts)


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else "models/minilm"
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 3000
    tj = json.load(open(model + "/tokenizer.json", encoding="utf-8"))
    vocab = tj["model"]["vocab"]
    unk = vocab[tj["model"]["unk_token"]]
    added = {a["content"]: a["id"] for a in tj.get("added_tokens", [])
             if not a.get("normalized", not a.get("special", False)) and not a.get("lstrip") and not a.get("rstrip")
             and not a.get("single_word") and a["content"]}
    toks = [t for t in vocab if t.isalpha() and t.isascii()]
    rng = random.Random(seed)
    texts = [random_text(rng, toks) for _ in range(count)]
    inp = "".join(t.replace("\n", " ") + "\n" for t in texts)
    srcs = [os.path.join("src", f) for f in sorted(os.listdir("src")) if f.endswith(".c") and f != "main.c"]
    os.makedirs("build", exist_ok=True)
    subprocess.run(["gcc", "-std=c17", "-D_GNU_SOURCE", "-O2", "-Isrc", "-o", "build/tok_driver", "tools/tok_driver.c"]
                   + srcs + ["-lm", "-lpthread"], check=True)
    res = subprocess.run(["build/tok_driver", model], input=inp.encode("utf-8"), capture_output=True, check=True)
    got = res.stdout.decode().split("\n")
    bad = 0
    for t, g in zip(texts, got):
        want = reference(t.replace("\n", " "), vocab, unk, added)
        if json.loads(g) != want:
            bad += 1
            if bad <= 5:
                print("DIFF", repr(t)[:200], "\n  c:  ", g[:200], "\n  ref:", want[:30])
    print("%d of %d texts differ" % (bad, len(texts)))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
