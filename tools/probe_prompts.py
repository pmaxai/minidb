#!/usr/bin/env python3
"""Checks embed()'s purpose prompts (config_sentence_transformers.json
"prompts" / "default_prompt_name") without touching models/: builds a
temporary models folder with a copy of minilm (symlinked files) that
defines prompts, then compares embed(t, 'pm', purpose) with
embed(prompt || t, 'minilm'), also through a generated column filled by a
multi-row INSERT and an UPDATE (the batch path).

usage: tools/probe_prompts.py [--bin ./minidb]   (exit 1 on a failure)"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

SQL = """SELECT vec_distance_cosine(embed('lost parcel', 'pm', 'query'), embed('query: lost parcel', 'minilm')) < 1e-6;
SELECT vec_distance_cosine(embed('lost parcel', 'pm', 'document'), embed('passage: lost parcel', 'minilm')) < 1e-6;
SELECT vec_distance_cosine(embed('lost parcel', 'pm'), embed('passage: lost parcel', 'minilm')) < 1e-6;
SELECT vec_distance_cosine(embed('lost parcel', 'pm', 'nosuch'), embed('lost parcel', 'minilm')) < 1e-6;
SELECT vec_distance_cosine(embed('lost parcel', 'minilm', 'query'), embed('lost parcel', 'minilm')) < 1e-6;
SELECT vec_distance_cosine(embed('lost parcel', 'pm', 'query'), embed('lost parcel', 'minilm')) > 1e-3;
CREATE TABLE d (id INTEGER PRIMARY KEY, body TEXT, v VECTOR(384) GENERATED ALWAYS AS (embed(body, 'pm', 'document')) STORED);
INSERT INTO d (body) VALUES ('my parcel never arrived'), ('the weather is sunny'), ('where is my package');
SELECT min(vec_distance_cosine(v, embed('passage: ' || body, 'minilm')) < 1e-6) FROM d;
UPDATE d SET body = body || ' today';
SELECT min(vec_distance_cosine(v, embed('passage: ' || body, 'minilm')) < 1e-6) FROM d;
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./minidb")
    a = ap.parse_args()
    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    src = os.path.join(repo, "models", "minilm")
    with tempfile.TemporaryDirectory() as tmp:
        for name in ("pm", "minilm"):
            os.mkdir(os.path.join(tmp, name))
            for f in os.listdir(src):
                os.symlink(os.path.join(src, f), os.path.join(tmp, name, f))
        with open(os.path.join(tmp, "pm", "config_sentence_transformers.json"), "w") as f:
            json.dump({"prompts": {"query": "query: ", "document": "passage: "}, "default_prompt_name": "document"}, f)
        env = dict(os.environ, MINIDB_MODELS=tmp)
        out = subprocess.run([a.bin, "--json"], input=SQL, capture_output=True, text=True, env=env).stdout.splitlines()
    bad = 0
    for line in out:
        j = json.loads(line)
        if not j.get("ok") or ("rows" in j and j["rows"] != [[1]]):
            bad += 1
            print("FAIL", line[:200])
    print(f"{len(out)} statements, {bad} failed")
    sys.exit(1 if bad or len(out) != SQL.count(";") else 0)


if __name__ == "__main__":
    main()
