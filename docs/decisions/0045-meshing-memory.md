# 0045: Leaner meshing: memory

Dec 7, 2026 · **phase 1 built; phases 2 to 5 planned** · follows decisions 0027, 0028 and 0046 · plan: `docs/plans/L1c-meshing-memory.md`

## Context

On the 100 mm gyroid at a 0.5 mm grid (`vstudio-cli bench-gyroid --size
100 --cell 0.5 --threads 4`) the engine peaks at about 1.25 GB. The
unmerged net and its merge set that peak; behind them, the stages after
the merge (the `Builder`'s stitching, `contain()` and `finish()`,
`closed_manifold()`) and the engine's containment check each stood within
a few hundred MB of it, so slimming the net alone (phase 2) would have
gained little (decision 0028 put it at 15 %). The plan has five phases,
each keeping every mesh, hash and golden value exactly as it was.

## Decision

Five phases, one PR each, in this order: 1 (the stages after the merge),
3 (compact ids in `mesh::Mesh`), the weld part of 5 (shared meshes in
`combine()`, the weld compacted in place), 2 (the net made and merged
slab by slab), 4 (generation within a memory budget, one design with
decision 0046's phase 2), and the GPU part of 5 only for a machine where
calibration gives the GPU the unmerged net. T1 (decision 0046, sparse
tiled sampling) landed first, so phase 1 was carried over its tiles and
phase 2 must stream over them.

## Phase 1 (built)

- `mesh_contents()` (dense and tiled) frees the clipped samples before
  the merge, which needs only the grid (`net_without_samples()`).
- The `Builder` keeps seam ids only for the vertices stitching appends
  (field vertices never have one), `finish()` consumes it, and
  `mesh_contents()` destroys it before `closed_manifold()`.
- `Builder::contain()` measures in fixed pieces with no per-vertex or
  per-triangle arrays; pushes fold by maximum, so the moves are the same
  on any thread count.
- `check_containment()` works each vertex and centroid out when read, in
  place of 32 bytes per vertex and per triangle.
- Two `return cond ? T{} : x;` returns (backend net, backend clip) copied
  `x`; they now return it by move.

Tests pin the meshes `main` made before the change (positions, indices
and ids by order of first appearance): contents moved inside a concave
boundary, a stitched flat seam, a bolted flange and curved seams (band
and half shell), each on 1, 3 and 12 threads (`test_mesher_lean.cpp`);
and mesh containment in a concave boundary (the octree path), on 1, 3
and 12 threads, with `main`'s count, reach and region
(`test_containment_lean.cpp`).

### Results

4-core cloud container, Ubuntu 24.04, GCC 13.3, `linux-gcc-release`,
`bench-gyroid --size 100 --cell 0.5 --threads 4`, `main` at 8cb16d4 (T1
merged). Peaks per stage from temporary marks (VmHWM, reset after each
stage; not committed). Mesh digests unchanged: `e5cdb4b8ba77111c` merged,
`402f515fa2389ee4` final.

| Stage | `main` (plan's table) | Phase 1 |
| --- | --- | --- |
| unmerged net | 1,184 MB | 1,211 MB |
| merge | 1,253 MB | 1,233 to 1,249 MB |
| `Builder`, seams | 412 MB | 321 MB |
| `Builder::contain()` | 750 MB | 322 to 326 MB |
| `Builder::finish()` | 823 MB | 606 to 625 MB |
| `closed_manifold()` | 1,079 MB | 756 to 775 MB |
| engine containment check | 949 MB, 0.65 s | 484 MB, 0.24 s |
| engine peak | 1,253 MB | 1,223 MB |
| engine time | 10.6 to 10.8 s | 9.7 to 9.8 s |

The phase's acceptance holds: `contain()` under 350 MB,
`closed_manifold()` under 800 MB, the containment check below the
resting state, and the engine faster. The overall peak barely moves; the
net and merge still set it, which is phase 2's job.

The octree path of `check_containment()` (any non-convex boundary)
recomputes a sample each time it reads one. On 2.7 million triangles in
an L-shaped boundary on 4 threads it took 6.7 to 7.6 s against `main`'s
7.4 to 7.5 s: within noise, since the classifier dominates. The octree
reads positions only (`Samples::point()`, no slack), so no per-node cache
was needed.

### Left for later

Keeping only `FieldContents`' samples' hash (the plan's item 3): T1 made
the samples tiled, which already drops most of them, and its tests read
the kept samples. `bench-gyroid --volumes N` moved to phase 4.
