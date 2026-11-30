# 0043: Sparse tiled sampling, and a memory budget in place of the sample cap

Nov 30, 2026 · **proposed, not built** · follows decisions 0011, 0019, 0028

## Context

Procedural contents are sampled on one grid over the boundary's bounding
box, `ceil(extent / cell) + 1` points an axis, and `grid_covering()`
refuses any grid of more than `kMaxGridSamples` (2^24, 16.8M) points with
`proc.sample.too_large`. The same check guards `convert.field_to_mesh`,
`inspect` and `bench-gyroid`. The count grows with the cube of
size / cell: a 100 mm box fits at 0.4 mm and is refused at 0.39 mm. Dallas
hits it often. Its comment says "64 MB of FP32"; no decision says why
2^24.

The question: should sampling and meshing be split into tiles, so the cap
stops limiting parts? And if so, how do tiles join without cracks, what
happens on the GPU, what stays deterministic, and what replaces the cap?

## What the cap actually guards

`vstudio-cli bench-gyroid --size 100 --threads 4` (gyroid infill in a
100 mm cube, wall 1.2, cell 8, sheet 0.8), on a 4-core cloud container
(Ubuntu 24.04, GCC 13.3, `linux-gcc-release`), stage by stage with each
stage's own peak:

| | 0.5 mm | 0.4 mm (94 % of the cap) |
| --- | --- | --- |
| samples | 8.1M | 15.8M |
| sample | 1.18 s, 48 MB | 2.05 s, 78 MB |
| clip | 0.48 s, 79 MB | 0.90 s, 138 MB |
| unmerged net | 1.83 s, 1,161 MB (4.77M crossed cubes) | 2.99 s, 1,836 MB (7.28M) |
| merge | 3.45 s, 1,201 MB | 5.35 s, 1,850 MB |
| whole `mesh_contents()` | 7.8 s, 1,286 MB | 11.3 s, 1,971 MB |
| engine | 10.3 s | 18.1 s |
| final mesh | 9.6M triangles | 14.6M triangles |

Two things follow:

- **The samples are 7 % of the peak.** Both copies (the field and the
  clipped field) are 138 MB of 1,971 MB at the cap. The rest is the
  surface: the unmerged net, the merge and the mesh, about **270 bytes per
  crossed cube** at both sizes (1,286 MB / 4.77M, 1,971 MB / 7.28M). A
  crossed cube is one the clipped surface passes through.
- **Crossed cubes are not samples.** They follow the surface's area over
  cell², not the box's volume over cell³. A gyroid fills its box with
  surface, so it crosses 60 % of the cubes at 0.5 mm; a skin or a slim
  part crosses a few percent.

So the cap limits the wrong quantity. It refuses slim parts whose mesh
would be small, and its 64 MB says nothing about the gigabytes a dense
infill really takes.

## Where the samples go

`scripts/analysis/tile_occupancy.py` samples four shapes in a 100 mm box
with numpy fields that approximate vs_proc's (same clip, same skin, the
gyroid's `|f| / |grad f|` with its 0.1 floor). For case A it counts
4.77M and 7.29M crossed cubes at 0.5 and 0.4 mm; `bench-gyroid` counts
4,772,496 and 7,280,364, so the model is close. "Tiles crossed" is the
share of 16³-cube tiles with any crossing (exact, from the samples);
"kept by bounds" is what a conservative classifier keeps: the boundary
distance at the tile's centre ± half its diagonal, the gyroid given no
bound at all.

| Case | Cell | Samples | Crossed cubes | Tiles crossed | Kept by bounds |
| --- | --- | --- | --- | --- | --- |
| A gyroid infill (cell 8) in a 100 mm cube | 0.5 mm | 8.1M | 4.77M (59.7 %) | 100 % | 100 % |
| B skin of a 100 mm sphere | 0.5 mm | 8.1M | 0.37M (4.6 %) | 35.3 % | 39.0 % |
| C gyroid infill (cell 20) in a 100 mm sphere | 0.5 mm | 8.1M | 1.27M (15.8 %) | 64.5 % | 66.2 % |
| D diagonal rod (r 8), gyroid infill | 0.5 mm | 8.1M | 0.19M (2.3 %) | 9.9 % | 9.9 % |
| A | 0.25 mm | 64.5M | 18.8M (29.3 %) | 100 % | 100 % |
| B | 0.25 mm | 64.5M | 1.47M (2.3 %) | 21.4 % | 23.8 % |
| C | 0.25 mm | 64.5M | 5.09M (8.0 %) | 60.0 % | 62.5 % |
| D | 0.25 mm | 64.5M | 0.75M (1.2 %) | 5.4 % | 6.2 % |

Every 0.25 mm row is 3.8 times the cap and refused today. A cheap bound
keeps nearly no more tiles than the exact answer, and the finer the grid
the more of it is empty.

## Candidates

1. **Raise or configure the cap.** One line. Lets slim parts through, but
   still samples every point of the box (case D at 0.25 mm: 64.5M samples
   for a 0.2 GB mesh) and still says nothing true about memory.
2. **Tiles meshed independently, then welded.** Each tile samples its own
   box (sharing the face samples with its neighbours), runs surface nets
   and is joined to the next by position. Caps the net's memory per tile.
   But the merge's collapses depend on neighbouring cubes (decision 0019),
   so tiles merged apart give a different mesh from the reference, and
   cubes on a tile face must be left unmerged (or merged in a second pass)
   to keep the two sides conforming. Every mesh and golden hash would
   move, the seam stitch would meet tile borders inside a patch, and
   decision 0028 already bounds the merge's memory without any of this.
3. **Sparse tiles on one lattice (recommended).** Keep one global grid
   (same origin, same cell, same `(i, j, k)` for every point) but store
   samples only in tiles the surface may cross. A tile is skipped when a
   bound on the field over its box proves every sample has one sign, so it
   holds no crossed cube. Nothing is stitched, because nothing is cut: the
   mesher walks the same cubes in the same order and skips only cubes that
   would have made nothing.
4. **Adaptive or hierarchical meshing** (octree, adaptive dual contouring,
   coarse cells away from the surface or the seams). The only candidate
   that cuts the triangle count, which is what limits case A. But it
   changes every mesh, breaks the bit-exact reference of decision 0019 and
   the GPU mirror, and the seam stitch assumes one cell size ("within a
   cell of the patch", "within three cells of the outline", decision
   0011). A project of its own, if case A becomes the problem; not here.

## Decision (proposed)

### 1. Sparse tiles on one lattice

- **`SparseGrid`**: the lattice (`GridSpec` as today), divided into tiles
  of `kTileCubes` = 16 cubes a side, each tile *outside* (every sample
  ≥ 0), *inside* (every sample < 0) or *stored*. A stored tile owns the
  samples `[16t, 16t + 16)` on each axis; the mesher reads the +1 face
  from the neighbour. Where that neighbour is skipped, its face samples
  next to a stored tile are sampled too (a halo), so a stored tile's cubes
  always have all eight corners. At full occupancy (case A) this is
  exactly the dense grid's samples, with no tile overhead.
- **Points by global index.** A sample's position is always
  `origin + i * cell` with the global `i`, never a tile origin plus a local
  offset, so a point's value is the dense grid's bit for bit, on the CPU
  and the GPU.
- **`FieldExpr::bound(box)`**: an interval over a box, never narrower
  than the samples can be. Combinators use interval arithmetic (union,
  intersection, difference, negate, abs, add, multiply, scale, clamp,
  offset, shell; smooth booleans through their monotonicity). Fields that
  are distances (sphere, box, cylinder, plane, half space, mesh signed
  and unsigned, strut lattices, Voronoi walls, decision 0042) use their
  value at the box's centre ± the half diagonal; `TriangleDistance` may
  later give the exact box distance from its BVH. TPMS, instances and
  anything without a bound return (−∞, ∞): never skipped, still correct.
  The clip is a max with the boundary's distance, so even an unbounded
  infill is skipped outside the boundary (case D: 94 % of the box). A
  small margin covers FP64 rounding and the FP32 sample (a value that
  rounds to −0 counts as outside, as in `surface_nets()`).
- **Classification is on the clipped field**, on the calling thread
  (thousands of tiles, microseconds each). Tiles on the grid's edge that
  would be inside are stored, because the mesher pads the grid with
  outside samples (only `convert.field_to_mesh`, which has no clip, can
  have one).
- **Sampling, clip and unmerged net** walk stored tiles in grid order
  (z layers of tiles on the pool, as today) and produce the same
  `UnmergedNet` as the dense path, element for element. `merge_net()`,
  the seams, containment and everything after the net are
  unchanged: they already work on crossed cubes only.
- **The dense path stays as the reference**, as `surface_nets_reference()`
  did in decision 0019: tests compare sparse and dense meshes element by
  element.

Why tiles of 16: one tile is 4,096 samples (16 KB), the classifier runs on
about 15,600 tiles for a 0.25 mm 100 mm box, and the measurements above
use it. 32 keeps more tiles (case B at 0.5 mm: 54.8 % against 35.3 %).
To be timed in phase 1, not fixed now.

### 2. A memory budget in place of the sample cap

- **Lattice limit** (`proc.sample.too_large`, kept): only what the index
  arithmetic needs, at most 2^20 points an axis. In the ±1,000 mm working
  space that allows a 2 µm cell; it should never be hit in practice.
- **Memory budget** (`proc.mesh.too_large`, new): an estimate of the
  peak, checked twice, before the work it guards:
  1. after classification, before sampling: stored samples × 8 bytes
     (field and clip);
  2. after the clip, before the net: that, plus crossed cubes × 270 bytes,
     the measured peak per crossed cube (counted by a cheap pass over
     stored tiles; the CPU net already counts before it fills).

  The budget is `EngineOptions::procedural_memory_bytes`, default half the
  machine's physical memory, with `vstudio-cli --memory-budget <GB>`.
  It is a resource limit, not a result: it stays out of cache keys and a
  `too_large` failure is not cached, as a cancelled job isn't (decision
  0027), so a larger budget or another machine just tries again.
- **The message says what fits.** Crossed cubes go with 1 / cell² and
  stored samples roughly so, so the message gives the estimate, the
  budget and a cell that fits: "A 0.25 mm cell needs about 5.6 GB here
  (18.8M crossed cells), more than the 4 GB budget; a 0.3 mm cell fits."
  The node editor's `samples` output of `convert.field_to_mesh` becomes
  the samples actually evaluated.

### 3. Files, hashes, GPU

- **`FieldContents`** keeps the field's samples for the stored tiles only,
  plus the tile map. Its hash covers the lattice, the map and the stored
  samples, so the engine output hash of every procedural sample changes
  once, with a `kEngineVersion` bump (2 to 3). Every *mesh* stays bit for
  bit what it is today; the tests check those hashes, not just the
  output hashes. The contents cache counts the stored bytes, so a slim
  part stops taking 64 MB of the cache per volume.
- **GPU sampling**: `SamplingBackend` gets an optional `sample_tiles()`
  (a list of stored tiles, one dispatch with tile indices in a buffer);
  a backend that doesn't implement it declines and the CPU samples. The
  GLSL point is the global-index formula above, so no new exactness
  question arises. The meshing backend declines sparse grids at first;
  calibration (decision 0019) already keeps every meshing stage on the CPU
  on the desktop.
- **Determinism**: classification depends only on the field and the
  lattice, never on threads or the backend. A wrong *stored* costs time;
  a wrong *skipped* would change the mesh, so it is what the tests hunt.

## Expected gains

At 0.25 mm in a 100 mm box (64.5M samples, refused today), using the
measured 0.2 µs a sample for sampling and clip on 4 threads, and 270 bytes
a crossed cube. Estimates; phase 1 replaces them with measurements.

| Case | Samples stored | Sample and clip, dense → sparse | Estimated peak |
| --- | --- | --- | --- |
| A gyroid infill in a cube | 64.5M (100 %) | 13 s → 13 s | 5.6 GB |
| B skin of a sphere | 15.4M (24 %) | 13 s → 3.1 s | 0.5 GB |
| C coarse gyroid in a sphere | 40.3M (63 %) | 13 s → 8.2 s | 1.7 GB |
| D diagonal rod with infill | 4.0M (6 %) | 13 s → 0.8 s | 0.2 GB |

The unmerged net's scan of uncrossed cubes (part of its 1.8 s at 8.1M
samples) shrinks the same way. For A nothing gets faster or smaller: its
surface really is everywhere, and the budget is what lets it run on a
machine with the memory, or says honestly that it can't. Cutting A's
triangles is candidate 4 or a coarser cell.

## Plan

**Phase 1: sparse sampling, the same meshes.** `FieldExpr::bound()`,
`SparseGrid`, classification, sparse `sample()`, `clip_to_boundary()` and
`unmerged_net_cpu()`; the generator, `convert.field_to_mesh` and
`inspect` on it. The cap counts stored samples (same 2^24), so nothing
that runs today is refused and slim parts get through at once.
`kEngineVersion` 3. `bench-gyroid --boundary cube|sphere|rod` to measure
the table above for real. Tests:
- the classifier against dense samples on thousands of random field trees
  (every op, exact zeros, tiny boxes, the grid's edges): no skipped tile
  may hold a sample of the wrong sign;
- sparse against dense meshes element by element (random fields, every
  template, the four cases at a coarse cell) at 1, 3 and 12 threads;
- every mesh hash in the existing suites unchanged; the output hashes
  regenerated once, deliberately.

**Phase 2: the memory budget.** `proc.mesh.too_large`, the two-step
estimate, `EngineOptions::procedural_memory_bytes`, the CLI flag, the
message with a cell that fits, not cached. The 2^24 count goes; the
lattice limit stays. Check the 270-byte figure on the desktop with
Windows' allocator and on the sparse cases, and calibrate it if needed.

**Phase 3, when measured to pay:** `sample_tiles()` on the GPU (for the
L4 VM, where the GPU samples faster); fusing the net and the merge per
slab of tiles (decision 0028's option 3), which would bring the peak
toward the final mesh's size.

## Consequences

- Slim, hollow and diagonal parts mesh at cells several times finer than
  today in the same memory, and faster.
- Dense infills are limited by memory they really need, not by a count
  that is 7 % of it; the error says how much and what cell fits.
- One `kEngineVersion` bump: caches regenerate once; meshes don't change.
- A new field op must give a bound or accept being sampled everywhere;
  the random-tree test covers each op.
