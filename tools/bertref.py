#!/usr/bin/env python3
"""Checks embed(text, MODEL) of a BERT-type (sentence-transformers) model
against a numpy forward pass written from the published architecture:
[CLS] tokens [SEP] (tokens from tools/tokdiff.py's reference tokenizer,
cut at max_seq_length), embeddings + LayerNorm, N post-LN encoder layers
(12-head attention, exact GELU), mean pooling, L2 normalization.
    python3 tools/bertref.py [MODEL] [SEED] [COUNT]
"""
import json
import math
import os
import random
import re
import struct
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tokdiff  # noqa: E402

DT = {"F32": np.float32, "F16": np.float16}


def load(path):
    with open(path, "rb") as f:
        n = struct.unpack("<Q", f.read(8))[0]
        h = json.loads(f.read(n))
        data = f.read()
    out = {}
    for k, v in h.items():
        if k == "__metadata__" or v["dtype"] not in DT:
            continue
        a, b = v["data_offsets"]
        out[k] = np.frombuffer(data[a:b], dtype=DT[v["dtype"]]).reshape(v["shape"]).astype(np.float64)
    return out


def ln(x, w, b, eps):
    m = x.mean(-1, keepdims=True)
    v = ((x - m) ** 2).mean(-1, keepdims=True)
    return (x - m) / np.sqrt(v + eps) * w + b


def forward(W, cfg, ids):
    H, nh = cfg["hidden_size"], cfg["num_attention_heads"]
    eps = cfg.get("layer_norm_eps", 1e-12)
    T = len(ids)
    x = W["embeddings.word_embeddings.weight"][ids] + W["embeddings.position_embeddings.weight"][:T] \
        + W["embeddings.token_type_embeddings.weight"][0]
    x = ln(x, W["embeddings.LayerNorm.weight"], W["embeddings.LayerNorm.bias"], eps)
    dh = H // nh
    erf = np.vectorize(math.erf)
    for l in range(cfg["num_hidden_layers"]):
        p = "encoder.layer.%d." % l
        lin = lambda z, n: z @ W[p + n + ".weight"].T + W[p + n + ".bias"]  # noqa: E731
        q, k, v = lin(x, "attention.self.query"), lin(x, "attention.self.key"), lin(x, "attention.self.value")
        ctx = np.zeros_like(x)
        for h in range(nh):
            s = slice(h * dh, (h + 1) * dh)
            sc = q[:, s] @ k[:, s].T / math.sqrt(dh)
            sc = np.exp(sc - sc.max(-1, keepdims=True))
            sc /= sc.sum(-1, keepdims=True)
            ctx[:, s] = sc @ v[:, s]
        x = ln(lin(ctx, "attention.output.dense") + x, W[p + "attention.output.LayerNorm.weight"],
               W[p + "attention.output.LayerNorm.bias"], eps)
        i = lin(x, "intermediate.dense")
        i = 0.5 * i * (1 + erf(i / math.sqrt(2)))
        x = ln(lin(i, "output.dense") + x, W[p + "output.LayerNorm.weight"], W[p + "output.LayerNorm.bias"], eps)
    v = x.mean(0)
    return v / np.linalg.norm(v)


def tokens(text, vocab, unk):
    """The reference tokenizer's ids, special tokens in the text as those tokens."""
    ids = []
    for part in re.split(r"(\[(?:PAD|UNK|CLS|SEP|MASK)\])", text):
        ids += [vocab[part]] if re.fullmatch(r"\[[A-Z]+\]", part) and part in vocab else tokdiff.reference(part, vocab, unk)
    return ids


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else "minilm"
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 20
    d = os.path.join("models", model)
    W = load(os.path.join(d, "model.safetensors"))
    cfg = json.load(open(os.path.join(d, "config.json")))
    maxlen = json.load(open(os.path.join(d, "sentence_bert_config.json")))["max_seq_length"]
    tj = json.load(open(os.path.join(d, "tokenizer.json"), encoding="utf-8"))
    vocab = tj["model"]["vocab"]
    unk = vocab[tj["model"]["unk_token"]]
    toks = [t for t in vocab if t.isalpha() and t.isascii()]
    rng = random.Random(seed)
    texts = ["lost parcel", "where is my package", "the weather is sunny today"]
    texts += [tokdiff.random_text(rng, toks).replace("\n", " ") for _ in range(count)]
    texts.append(" ".join(rng.choice(toks) for _ in range(400)))  # longer than the limit
    sql = "".join("SELECT vec_to_json(embed('%s', '%s'));\n" % (t.replace("'", "''"), model) for t in texts)
    out = subprocess.run(["./minidb", "--json"], input=sql.encode(), capture_output=True, check=True).stdout
    sims = []
    for t, line in zip(texts, out.decode().split("\n")):
        got = np.array(json.loads(json.loads(line)["rows"][0][0]), dtype=np.float64)
        ids = [vocab["[CLS]"]] + tokens(t, vocab, unk)[:maxlen - 2] + [vocab["[SEP]"]]
        ref = forward(W, cfg, ids)
        sims.append(float(ref @ got / np.linalg.norm(got)))
    print("%s: %d texts, min cosine %.7f, mean %.7f" % (model, len(sims), min(sims), sum(sims) / len(sims)))


main()
