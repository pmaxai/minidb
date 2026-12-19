"""Simulation (numpy): how many rows a 4-bit first pass keeps for far
queries, with codes of x (as vcache's 4-bit copy) or of the residual
x - c from the row's k-means centroid. Rows are kept when their 4-bit
lower bound reaches the k-th exact distance + 0.01 (the int8 cut).

usage: tools/sim_resid4.py QUERIES.jsonl [N] [LISTS]
QUERIES.jsonl: minidb --json output lines of SELECT vec_to_json(embed(...)).
Base vectors: the bench's base_200000x384_s42_1.f32 (tests/bench.py makes it).
"""
import json
import sys

import numpy as np
N = int(sys.argv[2]) if len(sys.argv) > 2 else 100000
X = np.fromfile('/tmp/minidb-bench-data/base_200000x384_s42_1.f32', dtype=np.float32, count=N * 384).reshape(N, 384)
Q = np.array([json.loads(l)['rows'][0][0]['vector'] if isinstance(json.loads(l)['rows'][0][0], dict) else json.loads(json.loads(l)['rows'][0][0]) for l in open(sys.argv[1])], dtype=np.float32)
Q /= np.linalg.norm(Q, axis=1, keepdims=True)
rng = np.random.default_rng(1)
# k-means (L lists) on a sample, a few iterations
L = int(sys.argv[3]) if len(sys.argv) > 3 else 300
C = X[rng.choice(N, L, replace=False)].copy()
samp = X[rng.choice(N, min(N, 30000), replace=False)]
for it in range(6):
    a = np.argmax(samp @ C.T, axis=1)
    for j in range(L):
        m = samp[a == j]
        if len(m): C[j] = m.mean(0)
assign = np.empty(N, dtype=np.int32)
for s in range(0, N, 20000):
    assign[s:s+20000] = np.argmax(X[s:s+20000] @ C.T, axis=1)
def code4(V):
    # per-row scale: 7 levels each side (as minidb: -7..7), error norm per row
    mx = np.abs(V).max(1, keepdims=True); mx[mx == 0] = 1
    s = 7.0 / mx
    c = np.clip(np.rint(V * s), -7, 7)
    rec = c / s
    err = np.linalg.norm(V - rec, axis=1)
    return rec, err
recA, errA = code4(X)
R = X - C[assign]
recR, errR = code4(R)
print('mean |r|', np.linalg.norm(R, axis=1).mean(), 'err abs', errA.mean(), 'err resid', errR.mean())
k = 50
for name, rec, err, base in [('absolute', recA, errA, None), ('residual', recR, errR, C)]:
    kept = []
    for q in Q:
        a = rec @ q
        if base is not None: a = a + (base @ q)[assign]
        lb = 1 - a - err   # |q|=1
        ub = 1 - a + err
        ex = 1 - X @ q
        cut = np.partition(ex, k)[k - 1] + 0.01
        kept.append(np.mean(lb <= cut))
    kept = np.array(kept)
    print(f'{name:9s} 4-bit kept: median {np.median(kept):.3f} min {kept.min():.3f} max {kept.max():.3f}')
