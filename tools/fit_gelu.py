#!/usr/bin/env python3
"""Fits the polynomial erf of amx.c gelu512: erf(z) ~ z * P(z^2) with P of
degree 8 (odd degree 17), least squares on 600 Chebyshev nodes of
[0, 3.2] (z is clamped to +-3.2 before), and prints the coefficients as
f32 plus the worst errors of erf and of GELU over x in [-8, 8].

usage: python3 tools/fit_gelu.py [terms] [zmax]"""
import math
import struct
import sys


def fit(n, zmax, npts=600):
    xs = [zmax * (1 - math.cos(math.pi * (i + 0.5) / npts)) / 2 for i in range(npts)]
    a = [[x * x ** (2 * k) for k in range(n)] for x in xs]
    b = [math.erf(x) for x in xs]
    m = [[sum(a[r][i] * a[r][j] for r in range(npts)) for j in range(n)] for i in range(n)]
    v = [sum(a[r][i] * b[r] for r in range(npts)) for i in range(n)]
    for i in range(n):  # Gaussian elimination with partial pivoting
        p = max(range(i, n), key=lambda r: abs(m[r][i]))
        m[i], m[p] = m[p], m[i]
        v[i], v[p] = v[p], v[i]
        for r in range(i + 1, n):
            f = m[r][i] / m[i][i]
            for c in range(i, n):
                m[r][c] -= f * m[i][c]
            v[r] -= f * v[i]
    c = [0.0] * n
    for i in reversed(range(n)):
        c[i] = (v[i] - sum(m[i][j] * c[j] for j in range(i + 1, n))) / m[i][i]
    return c


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 9
    zmax = float(sys.argv[2]) if len(sys.argv) > 2 else 3.2
    cf = [struct.unpack('f', struct.pack('f', x))[0] for x in fit(n, zmax)]
    err = gerr = 0.0
    for i in range(20001):
        x = -8 + 16 * i / 20000
        z = x * 0.70710678118654752
        zc = max(-zmax, min(zmax, z))
        t = zc * zc
        p = cf[-1]
        for k in range(n - 2, -1, -1):
            p = p * t + cf[k]
        e = max(-1.0, min(1.0, zc * p))
        err = max(err, abs(e - math.erf(z)))
        gerr = max(gerr, abs(0.5 * x * (1 + e) - 0.5 * x * (1 + math.erf(z))))
    print("erf error %.2e, GELU error %.2e" % (err, gerr))
    print("coefficients c0 .. c%d (of z^0, z^2, ...):" % (n - 1))
    print(", ".join("%.9e" % x for x in cf))


if __name__ == "__main__":
    main()
