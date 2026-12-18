#!/usr/bin/env python3
"""Checks embed(text, MODEL) of a static (model2vec) model against a numpy
reference: tokens from tools/tokdiff.py's reference tokenizer (no special
tokens, [UNK] dropped, at most 512), mean of the embedding rows,
normalized. Prints the lowest and mean cosine similarity.
    python3 tools/embedref.py [MODEL] [SEED] [COUNT]
"""
import json
import os
import random
import struct
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tokdiff  # noqa: E402


def load_embeddings(path):
    with open(path, "rb") as f:
        n = struct.unpack("<Q", f.read(8))[0]
        header = json.loads(f.read(n))
        base = 8 + n
        name = "embeddings" if "embeddings" in header else [k for k in header if k != "__metadata__"][0]
        t = header[name]
        assert t["dtype"] == "F32"
        f.seek(base + t["data_offsets"][0])
        return np.frombuffer(f.read(t["data_offsets"][1] - t["data_offsets"][0]), dtype=np.float32).reshape(t["shape"])


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else "potion"
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 300
    d = os.path.join("models", model)
    emb = load_embeddings(os.path.join(d, "model.safetensors"))
    tj = json.load(open(os.path.join(d, "tokenizer.json"), encoding="utf-8"))
    vocab = tj["model"]["vocab"]
    unk = vocab[tj["model"]["unk_token"]]
    toks = [t for t in vocab if t.isalpha() and t.isascii()]
    rng = random.Random(seed)
    texts = [tokdiff.random_text(rng, toks).replace("\n", " ") for _ in range(count)]
    sql = "".join("SELECT vec_to_json(embed('%s', '%s'));\n" % (t.replace("'", "''"), model) for t in texts)
    out = subprocess.run(["./minidb", "--json"], input=sql.encode(), capture_output=True, check=True).stdout
    sims = []
    for t, line in zip(texts, out.decode().split("\n")):
        got = np.array(json.loads(json.loads(line)["rows"][0][0]), dtype=np.float64)
        ids = [i for i in tokdiff.reference(t, vocab, unk) if i != unk][:512]
        ref = emb[ids].astype(np.float64).mean(axis=0) if ids else np.zeros(emb.shape[1])
        nr = np.linalg.norm(ref)
        ref = ref / nr if nr > 0 else ref
        ng = np.linalg.norm(got)
        if nr == 0 or ng == 0:
            sims.append(1.0 if nr == ng else 0.0)
        else:
            sims.append(float(ref @ got / ng))
    print("%s: %d texts, min cosine %.7f, mean %.7f" % (model, len(sims), min(sims), sum(sims) / len(sims)))


main()
