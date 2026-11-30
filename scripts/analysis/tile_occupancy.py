#!/usr/bin/env python3
"""Tile occupancy of procedural contents on a sampling grid (decision 0043).

For four shapes in a 100 mm box, at a grid cell given on the command line,
prints the share of grid cubes the clipped surface crosses (what surface nets
meshes), the share of 16^3-cube tiles holding a crossing (what sparse sampling
must sample, found exactly from the samples), and the share a conservative
classifier keeps (boundary distance at the tile centre +- half the tile's
diagonal; the gyroid gets no bound). numpy only; works in z slabs of tiles.

The fields approximate vs_proc's (box and sphere distances, the gyroid's
|f| / |grad f| with the same 0.1 floor, the skin as max(b, -b - wall), the clip
as max(f, b + 0.01)); case A's crossed cubes match bench-gyroid's to 0.2 %.

    python3 scripts/analysis/tile_occupancy.py 0.5 ABCD
"""
import sys

import numpy as np

T = 16       # cubes per tile side
WALL = 1.2   # skin thickness, as bench-gyroid
INSET = 0.01 # kContentsInset
LO, HI = np.zeros(3), np.full(3, 100.0)


def box_sd(p, lo, hi):
    c, h = (lo + hi) / 2, (hi - lo) / 2
    q = [np.abs(p[i] - c[i]) - h[i] for i in range(3)]
    outside = np.sqrt(sum(np.maximum(qi, 0) ** 2 for qi in q))
    return outside + np.minimum(np.maximum(np.maximum(q[0], q[1]), q[2]), 0)


def sphere_sd(p, c, r):
    return np.sqrt(sum((p[i] - c[i]) ** 2 for i in range(3))) - r


def rod_sd(p, a, b, r):
    a, b = np.asarray(a, float), np.asarray(b, float)
    d = b - a
    t = np.clip(sum((p[i] - a[i]) * d[i] for i in range(3)) / (d @ d), 0, 1)
    return np.sqrt(sum((p[i] - a[i] - t * d[i]) ** 2 for i in range(3))) - r


def gyroid(p, cell, thickness):
    w = 2 * np.pi / cell
    x, y, z = (pi * w for pi in p)
    sx, cx, sy, cy, sz, cz = np.sin(x), np.cos(x), np.sin(y), np.cos(y), np.sin(z), np.cos(z)
    f = sx * cy + sy * cz + sz * cx
    g = np.sqrt((cx * cy - sz * sx) ** 2 + (cy * cz - sx * sy) ** 2 + (cz * cx - sy * sz) ** 2)
    return np.abs(f) / (w * np.maximum(g, 0.1)) - thickness / 2


def skin(b):
    return np.maximum(b, -b - WALL)


CASES = {
    "A": ("gyroid infill (cell 8) in a 100 mm cube", lambda p: box_sd(p, LO, HI), True,
          lambda p, b: np.minimum(skin(b), gyroid(p, 8, 0.8))),
    "B": ("skin of a 100 mm sphere", lambda p: sphere_sd(p, (50, 50, 50), 50), False,
          lambda p, b: skin(b)),
    "C": ("gyroid infill (cell 20) in a 100 mm sphere", lambda p: sphere_sd(p, (50, 50, 50), 50), True,
          lambda p, b: np.minimum(skin(b), gyroid(p, 20, 0.8))),
    "D": ("diagonal rod (r 8) with gyroid infill", lambda p: rod_sd(p, (8, 8, 8), (92, 92, 92), 8), True,
          lambda p, b: np.minimum(skin(b), gyroid(p, 8, 0.8))),
}


def exact(boundary, contents, h):
    n = [int(np.ceil((HI[i] - LO[i]) / h)) + 1 for i in range(3)]
    ax = [LO[i] + np.arange(n[i]) * h for i in range(3)]
    mt = [(n[i] - 1 + T - 1) // T for i in range(3)]
    crossed = cubes = tiles = occupied = 0
    for kt in range(mt[2]):
        k0, k1 = kt * T, min(kt * T + T, n[2] - 1)
        p = np.meshgrid(ax[0], ax[1], ax[2][k0:k1 + 1], indexing="ij")
        b = boundary(p)
        neg = np.maximum(contents(p, b), b + INSET) < 0
        nz = k1 - k0
        s = sum(neg[i:i + n[0] - 1, j:j + n[1] - 1, k:k + nz].astype(np.int8)
                for i in (0, 1) for j in (0, 1) for k in (0, 1))
        c = (s > 0) & (s < 8)
        crossed += c.sum()
        cubes += c.size
        pad = np.zeros((mt[0] * T, mt[1] * T, T), bool)
        pad[:c.shape[0], :c.shape[1], :nz] = c
        o = pad.reshape(mt[0], T, mt[1], T, 1, T).any(axis=(1, 3, 5))
        tiles += o.size
        occupied += o.sum()
    return np.prod(n), crossed, cubes, occupied, tiles


def conservative(boundary, unbounded, h):
    n = int(np.ceil(100 / h)) + 1
    mt = (n - 1 + T - 1) // T
    c = (np.arange(mt) * T + T / 2) * h
    r = np.sqrt(3) * T * h / 2
    b = boundary(np.meshgrid(c, c, c, indexing="ij"))
    blo, bhi = b - r, b + r
    if unbounded:
        flo, fhi = np.full_like(b, -np.inf), np.full_like(b, np.inf)
    else:
        flo, fhi = np.maximum(blo, -bhi - WALL), np.maximum(bhi, -blo - WALL)
    lo, hi = np.maximum(flo, blo + INSET), np.maximum(fhi, bhi + INSET)
    return float((~((lo > 0) | (hi < 0))).mean())


def main():
    h = float(sys.argv[1]) if len(sys.argv) > 1 else 0.5
    for key in sys.argv[2] if len(sys.argv) > 2 else "ABCD":
        name, boundary, unbounded, contents = CASES[key]
        samples, crossed, cubes, occupied, tiles = exact(boundary, contents, h)
        kept = conservative(boundary, unbounded, h)
        print(f"{key} {name} at {h} mm: {samples / 1e6:.1f}M samples, "
              f"{crossed / 1e6:.2f}M crossed cubes ({100 * crossed / cubes:.2f} %), "
              f"tiles crossed {100 * occupied / tiles:.1f} %, kept by bounds {100 * kept:.1f} %")
        sys.stdout.flush()


if __name__ == "__main__":
    main()
