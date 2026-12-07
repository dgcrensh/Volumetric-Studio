# 0046: Sparse tiled sampling, and a memory budget in place of the sample cap

Nov 30, 2026 (renumbered from 0043, Dec 7) · **phase 1 built; phases 2 and 3 proposed** · follows decisions 0011, 0019, 0028; phase 2 is one design with decision 0045 (L1c)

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

## Decision

### 1. Sparse tiles on one lattice (phase 1, built)

- **`TileLayout`** (`tiles.hpp`): the lattice (`GridSpec` as before, from
  `lattice_covering()`), divided into tiles of `kTileCubes` = 16 cubes a
  side. Tile t owns samples `[16t, 16t + 16)` on each axis (the last tile
  also the lattice's last sample); its closed box reaches the next tile's
  first sample, so every cube lies in exactly one tile's closed box. Each
  tile is *Outside* (every sample of its closed box ≥ 0), *Inside* (every
  sample < 0), *Stored* (may be crossed: every sample it owns is
  evaluated) or *Halo* (one-sided, but a stored tile below it on some axis
  reads its lower faces, so those faces, and only those, are evaluated
  and kept). At full occupancy (case A) the values are exactly the dense
  grid's, with no tile overhead.
- **Points by global index.** A sample's position is always
  `grid.point(i, j, k)` with the global index, as `sample()` computes it,
  so every value is the dense grid's bit for bit.
- **`FieldExpr::bound(box)`**: an interval over a box, never narrower
  than the field. Combinators use interval arithmetic (union,
  intersection, difference, negate, abs, add, multiply, scale, clamp,
  offset, shell; smooth booleans through their monotonicity, since
  `smooth_min`'s partial derivatives are h and 1 − h). Fields that are
  distances (sphere, box, cylinder, plane, half space, mesh signed and
  unsigned, constant-thickness strut lattices, Voronoi walls) use their
  value at the box's centre ± the half diagonal. TPMS, graded lattices
  and instances are unbounded: never skipped, still correct. The clip is
  a max with the boundary's distance (also centre ± half diagonal), so
  even an unbounded infill is skipped outside the boundary. A slack of
  1e-6 mm plus 1e-9 of the value covers the bounds' own rounding.
- **`classify_tiles()`** works on the clipped field, on the pool, and
  never calls a tile on the lattice's edge Inside (surface nets pads the
  grid with outside samples; only `convert.field_to_mesh`, which has no
  clip, can have one). It depends only on the field, the lattice and the
  boundary, never on threads.
- **`sample_tiles()`, `clip_to_boundary()` and `unmerged_net()`** on
  `TiledSamples` evaluate and visit only stored tiles' cubes. The CPU
  net's loops are now templates over the padded samples (`Padded`, dense;
  `PaddedTiles`, tiled): rows skip one-sided tiles' cubes, and a grid
  point's edges are those of the cube it is the lowest corner of, so the
  polygon pass skips the same points. The net is the dense grid's,
  element for element. The 32-bit `cell_of` entry per cube of the grid
  became `CubeIndex`, a directory of 16³ blocks holding only crossed
  cubes, on the dense path too. `merge_net()`, the seams and containment
  are unchanged.
- **The dense path stays as the reference**, as `surface_nets_reference()`
  did in decision 0019: `test_tiles.cpp` compares the two.
- **The generator, `convert.field_to_mesh` and `bench-gyroid`** use tiles.
  The node's `samples` output is the points it evaluated. `inspect`'s
  preview is still dense: it samples a coarse grid.
- **Backends take dense grids.** When a sampling or meshing backend (the
  GPU) is installed and at least three quarters of the lattice is
  evaluated anyway, the generator samples and meshes the whole grid
  through the backends as before and keeps the tiles' values from it
  (`from_dense()`): the same samples and the same mesh, so the result
  never depends on which path ran (tested with exact pass-through
  backends). A tiled GPU path is phase 3.
- **The cap** counts stored values in phase 1 (still 2^24); the lattice
  itself may have up to 2^36 points (`kMaxLatticePoints`, about 4,096 a
  side), which keeps the classification to at most 2^24 tiles.

16 cubes a tile: one stored tile is 4,096 floats (16 KB) and a halo about
770, and the lattice of a 0.25 mm, 100 mm box has 15,625 tiles,
classified in under 2 ms on 4 threads. 32 keeps more tiles (case B at
0.5 mm: 54.8 % against 35.3 %).

### 2. A memory budget in place of the sample cap (phase 2, proposed)

This is one design with the concurrent-generation budget of L1c phase 4
(`docs/plans/L1c-meshing-memory.md`, decision 0045): one budget, one
estimate, one gate. That plan adds `EngineOptions::generation_memory_bytes`
(0 for no limit in the library; the app sets about half the machine's
physical memory; `vstudio-cli rebuild --memory <MiB>`) and a gate each job
takes its estimate from before its heavy stage and gives back after its
mesh. This decision adds only what takes the 2^24 count's place:

- **Lattice limit** (`proc.sample.too_large`, kept): only what the index
  arithmetic needs (`kMaxLatticePoints`, 2^36 points). In the ±1,000 mm
  working space it should never be hit in practice.
- **The estimate is the gate's.** Taken in two steps, before the work it
  guards: after classification, stored samples × 8 bytes (field and
  clip); after the clip, that plus crossed cubes × the measured bytes per
  crossed cube of the heaviest stage (270 today; L1c phases 1 to 3 lower
  it, and its figure is the one to use). The crossed-cube count is the
  same cheap pass over stored tiles that L1c phase 4 names.
- **One job larger than the whole budget is refused**, with
  `proc.mesh.too_large`, rather than let in when the gate is empty: once
  the 2^24 count goes, nothing else would stop it exhausting memory. This
  is the one change to L1c phase 4's gate as written ("a request larger
  than the whole budget is let in when nothing else holds any"); with no
  budget set (0) nothing is refused, as with no limit there today.
  The failure is a resource limit, not a result: it stays out of cache
  keys and isn't cached, as a cancelled job isn't (decision 0027), so a
  larger budget or another machine just tries again.
- **The message says what fits.** Crossed cubes go with 1 / cell² and
  stored samples roughly so, so the message gives the estimate, the
  budget and a cell that fits: "A 0.25 mm cell needs about 5.6 GB here
  (18.8M crossed cells), more than the 4 GB budget; a 0.3 mm cell fits."
  The node editor's `samples` output of `convert.field_to_mesh` is
  already the samples actually evaluated.

### 3. Files, hashes, GPU

- **`FieldContents::samples`** is `TiledSamples`: the field's values on
  stored tiles and halo faces, with the layout. Its hash covers the
  lattice, the tile states and the values, so a procedural volume's
  output hash changes. No `kEngineVersion` bump: no golden value, cache
  key or saved file covers `FieldContents` (it lives in memory only), and
  every mesh is unchanged; the bench's digests on the 100 mm gyroid are
  `main`'s. The contents cache counts the stored bytes, so a slim part no
  longer holds 64 MB of the cache per volume.
- **GPU sampling of tiles** (phase 3): `SamplingBackend` would get an
  optional `sample_tiles()` (stored tiles' indices in a buffer, one
  dispatch); the GLSL point is the global-index formula above, so no new
  exactness question arises.
- **Determinism**: a wrong *stored* costs time; a wrong *skipped* would
  change the mesh, so it is what the tests hunt.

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

## Phase 1 results

`vstudio-cli bench-gyroid --size 100 --threads 4` on the same 4-core
container as above; `--skin` meshes only the 1.2 mm skin (no infill), so
the surface is the cube's sides.

| Run | Before | Phase 1 |
| --- | --- | --- |
| gyroid, 0.5 mm | engine 10.3 s, peak 1,249 MB | 9.1 s, 1,255 MB; every tile stored; mesh digests `e5cdb4b8…` merged, `402f515f…` final, as before |
| skin, 0.5 mm | 8.1M samples | 1,197 of 2,197 tiles, 4.2M values; engine 1.6 s, 229 MB |
| skin, 0.25 mm | refused (64.5M samples) | 3,458 of 15,625 tiles, 15.7M values; engine 6.9 s, 830 MB |
| skin, 0.2 mm | refused | refused: 27.6M values, past 2^24 (phase 2) |
| gyroid, 0.39 mm | refused | refused: 17.2M values (phase 2) |

Classification took under 2 ms in every run. The skin at 0.5 mm keeps more
than its share of tiles because the lattice's last tile is half a tile
deep: the tile before it reaches within 4 mm of the skin, and the centre ±
half diagonal bound can't call it one-sided. An exact box distance from
the boundary's BVH would.

## Plan

**Phase 1: sparse sampling, the same meshes (done).** As above. Tests
(`test_tiles.cpp`):
- bounds against 80,000 values of 400 random field trees using every op;
- 90 random fields (every op) on random lattices, unclipped, in a box and
  in an L: no tile called one-sided has a sample of the other class in
  its closed box, the tiled samples equal the dense ones wherever kept,
  and the tiled net and mesh equal the dense ones element for element, on
  and off a pool;
- `mesh_contents()` from tiles against dense (a gyroid in an L, a sphere's
  skin, a lattice with a skin) on 1, 3 and 12 threads;
- the engine with exact pass-through backends against without: the same
  output hashes and kept samples;
- the cap on stored values, the lattice limit, cancellation.
Every existing suite passes unchanged but for three checks of what is
kept: `test_acceptance.cpp` and `test_data.cpp` read the kept samples,
and `test_mesher.cpp`'s `convert.field_to_mesh` evaluates fewer than the
41³ points of its grid.

**Phase 2: the memory budget, with L1c phase 4.** One PR, after L1c
phase 4's gate or as part of it: the two-step estimate feeding that gate,
`proc.mesh.too_large` for one job over the whole budget with a cell that
fits, not cached. The 2^24 count goes; the lattice limit stays. Check the
per-cube figure on the desktop with Windows' allocator and on the sparse
cases, and calibrate it if needed.

**Phase 3, when measured to pay:** `sample_tiles()` on the GPU (for the
L4 VM, where the GPU samples faster), exact box distances from the
boundary's BVH for tighter tiles, and fusing the net and the merge per
slab of tiles (decision 0028's option 3), which would bring the peak
toward the final mesh's size.

## Consequences

- Slim, hollow and diagonal parts mesh at cells several times finer than
  before in the same memory, and faster (phase 1).
- Dense infills are limited by memory they really need, not by a count
  that is 7 % of it; the error says how much and what cell fits.
- Meshes don't change; procedural output hashes do (they cover the kept
  samples), with no cache key or saved file affected.
- A new field op must give a bound or accept being sampled everywhere;
  the random-tree test covers each op.
