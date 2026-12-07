# L1c — Leaner meshing: memory (plan and handoff)

Dec 7, 2026 · follows H5 (decision 0027), the merge in slabs (decision 0028) and sparse tiled sampling (decision 0046, T1) · decision record: `docs/decisions/0045-meshing-memory.md`

**Status: phase 1 built** (on top of T1's tiles; see decision 0045).
Phases 2 to 5 planned. Phase 4's budget is one design with decision 0046's
phase 2.

This is a handoff: it is written for someone starting cold. Read
`CLAUDE.md` (the vs_proc, vs_mesh, vs_eval and vs_gpu essentials),
decisions 0019, 0027 and 0028, and `libs/vs_proc/include/vs/proc/mesher.hpp`
before the code. Line numbers below are at commit `a70098b`, before T1
(decision 0046) merged; T1 templated the net over dense and tiled
samples and replaced `cell_of` with a sparse `CubeIndex`, so they have
moved.

## Goal

Make a procedural volume's generation need about half the memory it does
now, bound what several volumes generating at once can take, and shrink
what every finished mesh costs to keep, with **exactly the current
results**: the same meshes bit for bit, the same hashes, cache keys and
golden values, on any thread count, with or without a GPU.

On the benchmark below the engine peaks at 1,253 MB today. The target is
about 600 MB after phases 1 to 3, with the engine resting at about 270 MB
(531 MB today) once the mesh is made.

## What must not change

1. **The mesh.** `surface_nets()` gives `surface_nets_reference()`'s mesh
   element for element (`test_parallel_mesher.cpp`). On the benchmark the
   merged mesh's digest is `e5cdb4b8ba77111c` and the final mesh's is
   `402f515fa2389ee4`; both must print unchanged after every phase.
2. **Hashes and files.** No golden hash, cache key, sample project or
   `kEngineVersion` changes. `output_hash()` (`cache.cpp:192`),
   `hash_value()` of a mesh (`types.cpp:106`) and the `VSMESH01` cache
   file (`cache.cpp:282`) must be fed the same bytes as today.
3. **The mirrors.** `surface_nets_reference.cpp` is not touched. If
   `unmerged_net_cpu()` changes what it computes, vs_gpu's `meshing.cpp`
   must change with it; this plan avoids that (phase 2 changes where
   values are stored and when, never the values).
4. **Thread counts.** CI runs the vs_proc and vs_eval suites on 1, 4 and
   16 threads (`VS_THREADS`). Run all three locally before a PR.

## What we measured (Dec 7, 2026)

A 4-core cloud container, Ubuntu 24.04, GCC 13.3, `linux-gcc-release`:

    build/linux-gcc-release/apps/vstudio-cli/vstudio-cli bench-gyroid --size 100 --cell 0.5 --threads 4

201³ = 8.1 million samples; an unmerged net of 42.5 million triangles and
21.2 million vertices in 4.77 million crossed cubes; a final mesh of 9.6
million triangles and 4.77 million vertices. Times vary by about ±0.5 s
between runs. Peak resident set per stage, inside the engine's run:

| Stage | `main` | With the phase 1 prototype |
| --- | --- | --- |
| clip | 102 MB | 101 MB |
| unmerged net | 1,184 MB | 1,183 MB |
| merge | 1,253 MB | 1,243 MB |
| `Builder`, seams | 412 MB | 317 MB |
| `Builder::contain()` | 750 MB | 322 MB |
| `Builder::finish()` | 823 MB | 614 MB |
| `closed_manifold()` | 1,079 MB | 760 MB |
| engine containment check | 970 MB | 500 MB |
| at rest afterwards | 531 MB | 500 MB |
| engine time | 11.2 s | 8.9 to 10.1 s |

Three things follow.

- **The grid is not the problem.** `kMaxGridSamples` caps it at 2^24
  samples, 64 MB. Everything large is the mesh.
- **The unmerged net is.** It costs about 233 bytes per crossed cube
  (4.5 vertices at 25 bytes, 9 triangles at 12, 13 bytes of cube
  bookkeeping) against 48 for the merged FP64 mesh, and all of it exists
  before the merge starts.
- **The finished mesh is more ids than geometry.** `mesh::Mesh` keeps a
  16-byte volume id per triangle and a 16-byte seam id per vertex
  (`mesh.hpp:42-44`): 228 MB of the 400 MB mesh here, on every mesh the
  caches, `last_valid_` and the weld keep.

And generation of several volumes multiplies all of it. With the phase 1
prototype in place, 60 mm gyroids at a 0.3 mm grid on 4 threads:

| Volumes | Engine peak | Engine time |
| --- | --- | --- |
| 1 | 813 MB | 7.6 s |
| 4 | 3,062 MB | 22.0 s (one after another would be about 30.5 s) |

### Measuring a stage

`bench-gyroid` prints the peaks of the stages it runs itself, but not of
the stages inside `mesh_contents()` or the engine. The table above came
from temporary marks, as decision 0028's did: a helper that prints
`VmHWM` from `/proc/self/status` and then writes `5` to
`/proc/self/clear_refs` (which resets the peak), called after each stage
of `mesh_contents()` and after the engine's generate and containment
steps. `apps/vstudio-cli/src/memory.cpp` has both halves
(`peak_rss_mb()`, `reset_peak_rss()`); copy them into the library for the
measurement and take them out again. Don't commit the marks.

The four-volume run used a temporary environment variable in
`run_bench_gyroid()` that copied the cube along x. Phase 4 needs it
properly: add `--volumes N` to `bench-gyroid` (boxes `size + 10` mm apart
along x, each with its own ids).

## Phase 1: after the merge, and small copies (Linux) — built

Built from the prototype patch, carried over T1's tiles (both
`mesh_contents()` overloads free their clipped samples before the merge).
Results and what changed from this plan are in decision 0045.

What it does:

- **`mesh_contents()` frees the clipped samples before the merge**, which
  only needs the grid (`mesher.cpp:1658`).
- **`Builder` keeps seam ids only for the vertices stitching appends.**
  Field vertices never have one, and seam vertices are always appended
  after them, so `movable(v)` is `v < field_vertices_`
  (`mesher.cpp:959`, 76 MB here).
- **`Builder::finish()` consumes the builder**, freeing the FP64
  positions once the FP32 ones are written, and `mesh_contents()`
  destroys it before `closed_manifold()` (`mesher.cpp:1691` ran with it
  alive: 313 MB).
- **`Builder::contain()` measures without arrays for everything**
  (`mesher.cpp:1396`). It built the triangles round every vertex and an
  excess per vertex and per triangle (about 340 MB) to move, usually, a
  few vertices near concave edges. Now the first round goes over vertices
  and triangles in fixed pieces, each piece keeping only what it wants
  pushed; the pushes fold by maximum, so the order can't matter; later
  rounds find the triangles round the pushed vertices by one pass. The
  moves are the same.
- **`check_containment()` works each sample out when asked**
  (`containment.cpp:288`) in place of 32 bytes per vertex and per
  triangle (440 MB here). On the convex path it is also twice as fast
  (0.67 s to 0.32 s).

What the prototype left to do, and what became of it:

1. **Done: timed, no slower.** The octree path of `check_containment()` is unmeasured.** The
   benchmark's boundary is a box, which takes the convex path. For any
   other boundary `Certifier::run()` now recomputes a sample each time it
   reads one, at every level. Time it on a non-convex boundary (the
   curved fixture, or a box with a keep-out cut) at a few million
   triangles, before and after. If it is slower, keep FP32 positions as
   the source but compute a group's samples once per node.
2. **Done.** Two returns copy what they mean to move.** `return stopped(cancel)
   ? UnmergedNet{} : net;` (`mesher.cpp:342`) and the same shape at
   `mesher.cpp:889`: a conditional expression with an lvalue copies it.
   The first copies the whole net (1.16 GB here) whenever a backend made
   it. Use `if (stopped(cancel)) return {}; return net;`.
3. **Not done; moved to "Later".** T1 made `FieldContents::samples` a
   `TiledSamples` (only stored tiles), which already cuts most of it.
   Keep the samples' hash, not the samples. `FieldContents::samples`
   (`generator.hpp:58`) stays in the cache for every procedural volume
   (4 bytes a sample, up to 64 MB each), and `FieldContents::hash()`
   rehashes it each time the engine calls `output_hash()` (up to three
   times a volume). Nothing reads the values afterwards except two tests
   (`test_data.cpp:126`, `test_acceptance.cpp:51`); the CLI reads the
   grid only. Keep the grid and the hash computed once (so
   `FieldContents::hash()` returns the same value), and let those tests
   sample the field themselves. This is the smallest item; skip it if
   the tests' intent suffers.
4. **Moved to phase 4**, the only phase that needs it:
   `bench-gyroid --volumes N` (above).
5. **Done** (`test_mesher_lean.cpp`, `test_containment_lean.cpp`). A boundary with a concave edge where `contain()` moves
   vertices, compared with the mesh `main` makes (generate the expected
   mesh's hash on `main` first); the same on 1, 3 and 12 threads; a
   stitched seam, flat and curved, so `finish()` writes seam ids from the
   sparse list; `check_containment()` on a mesh that pokes out of a
   non-convex boundary, with the same count, region and reach as `main`.

Acceptance: both digests unchanged; every suite passes on 1, 4 and 16
threads; on the benchmark `contain()` at most 350 MB, `closed_manifold()`
at most 800 MB, the engine's containment check no higher than the resting
state; engine time no worse than `main`.

This phase doesn't lower the overall peak (the net and the merge still
set it). It is what makes phase 2 worth doing: decision 0028 put phase
2's gain at 15 % because these stages stood right behind it.

## Phase 2: the net made and merged slab by slab (Linux)

Decision 0028's candidate 3. The merge already works through a window:
for cube layers `[k0, k1)` it builds fans for vertex layers `[k0 - 1,
k1]` from the triangles that can touch them, merges, then compacts
everything below in place (`merge_net()`, `mesher.cpp:654`). The whole
net is only there because it was made first. Make it as the merge needs
it.

- **What a slab needs.** Vertices (sums, counts, group starts, cube keys)
  for cube layers up to `k1 + 1`, and the triangles of grid point layers
  up to `k1 + 1`. A point layer's triangles have vertices in its own cube
  layer and the one below, so point layer `p` needs cube layers `p - 1`
  and `p` made first.
- **The one ordering rule.** `fan_polygon()` picks each fan's apex from
  the vertices' positions, sum / count, **before any merge**. A collapse
  changes the sums and counts of its cube's vertices. So point layer `p`
  must be fanned before any cube of layers `p - 1` or `p` is merged.
  Making point layers up to `k1 + 1` before merging `[k0, k1)` keeps
  that; write the invariant down next to the code and assert it.
- **Numbering.** Keep the net's global 32-bit vertex and triangle numbers
  (the merge depends on their order: it sorts neighbours and visits `u <
  x`), and store the window's arrays offset by a base, as `Fans` and
  `index` already are. `Merger` indexes `tri_`, `sum_` and `count_`
  directly; give it views that subtract the base.
- **One merge.** Don't write a second merge beside `merge_net()`. Put the
  slab loop over a source of layers: one source is a whole `UnmergedNet`
  (what `merge_net()` takes today, for backends and tests), the other
  makes layers from the samples. `unmerged_net_cpu()`'s per-layer
  functions (`count_cube_layer()`, `cube_layer()`, `point_layer()`)
  already count a layer and then fill it at an offset; they are the
  streaming source's body, a batch of layers at a time on the pool.
- **Output.** Final vertices and triangles go to the output arrays in
  place of the front of the net's. A test requires the merged mesh to
  hold no spare capacity. The crossed cube count (from the counting pass)
  predicts the size well: here the final mesh has exactly one vertex per
  crossed cube and 2.01 triangles.
- **Empty layers** are skipped as now, so memory still follows the
  crossings on H3's long thin grid.
- **Tiles.** Since T1 the net is made over dense (`Padded`) or tiled
  (`PaddedTiles`) samples and cubes are found through a sparse
  `CubeIndex`, not a whole `cell_of`. The streaming source must work over
  both, layer by layer, skipping one-sided tiles as `unmerged_net_on()`
  does.
- **Backends.** `surface_nets()` offers the grid to the installed
  `MeshingBackend` as now; if it makes the whole net, `merge_net()`
  merges it as today, and otherwise the streaming source runs. So
  vs_gpu is untouched and results never depend on which ran. On Dallas's
  desktop calibration keeps the unmerged net on the CPU (decision 0019),
  so the new path is the one used there. A per-slab backend is phase 5.
- **Cancellation** as now: between batches, per layer, per wave.
- **`mesh_contents()`** must keep the clipped samples alive through the
  merge again (undoing that part of phase 1, `net_without_samples()`):
  32 MB here dense, less when tiled.

Estimate, not measured: a window of about 20 of the 201 layers (116 MB),
fans (50 MB), the growing output (228 MB), both sample grids, `cell_of`
and the process's base come to 550 to 650 MB for this stage, against
1,243 MB. `closed_manifold()` at 760 MB is then the benchmark's peak.
Slabs of 8 layers save a little more and cost time (0028 measured 6.6 s
against 5.7 s for the merge); measure before changing
`kMergeSlabLayers`.

Tests, in `test_parallel_mesher.cpp`: everything it does for
`merge_net()` today, through the streaming source: slabs of 1, 2, 3, 5,
16 and 1,000 layers and batches of several sizes on the 1,000 small
random grids and the larger ones, serially and on 3 and 12 threads, each
equal to the reference element by element; crossings in the first and
last padded layer; crossed layers with empty layers between them; the
long thin grid; cancellation at several points returning within 250 ms
(`test_memory_and_cancel.cpp`); no spare capacity.

Acceptance: both digests unchanged; suites pass on 1, 4 and 16 threads;
on the benchmark the net and merge stage at most 700 MB and the engine's
peak at most 800 MB; merge and net together no more than 10 % slower
than `main`'s 5.3 s.

## Phase 3: a mesh's ids, compactly (Linux)

`mesh::Mesh::triangle_volumes` becomes runs (first triangle, volume id)
and `seam_vertices` a sparse list sorted by vertex (vertex, seam id). A
generated mesh is one run and only its seam vertices: 228 MB of 400 here
(the benchmark has no seams), on every copy that is kept.

- **One canonical form**, so the defaulted `operator==` still means what
  it did (tests compare meshes with it): neighbouring runs never share
  an id, no null id is stored, both lists are sorted. `Mesh::check()`
  reports a break as `mesh.invalid`.
- **Reading**: `volume_of(t)`, `seam_vertex(v)` and ways to walk runs
  and seam vertices in order. Loops over every vertex or triangle
  (`weld()`, `curved_seam_slack()` in `engine.cpp`, the per-volume 3MF
  split in `io.cpp:642-652`) should walk the lists beside their loop, not
  search per element. `combine()`'s "does any vertex belong to this seam"
  becomes a walk of the sparse list.
- **Writing**: `add_vertex()` and `add_triangle()` append as now (a null
  seam id stores nothing; a triangle with the last run's volume extends
  it). `Builder::finish()` writes one run and the seam vertices it
  appended. `attach_seam_vertices()` and `assign_volume()` are the other
  writers.
- **Bytes that must not change.** `hash_value()` hashes every triangle's
  volume id and every vertex's seam id (`types.cpp:106-107`): feed it the
  same sequence by expanding as it hashes. `encode_mesh()` writes both
  arrays in full into `VSMESH01` (`cache.cpp:282-295`): keep writing them
  in full and compress on reading, so projects' saved caches stay valid.
  (A smaller `VSMESH02` is a later, separate change.) `output_hash()`
  reads positions and indices only.
- **Where**: about 58 uses in 15 files outside tests (vs_mesh's `mesh`,
  `seam`, `weld`, `combine`, `io`; vs_eval's `cache`, `engine`; vs_proc's
  `mesher`, `types`, `inspect`; `mesh_commands.cpp`) and 31 in tests.
  `Mesh::memory_bytes()` counts the new arrays.

Acceptance: every suite and golden unchanged; a round trip through
`encode_mesh()` / `decode_mesh()` byte-identical to `main`'s file for a
stitched mesh; on the benchmark the final mesh about 172 MB, `finish()`
at most 420 MB, `closed_manifold()` at most 560 MB, at rest about 270 MB.

After this `closed_manifold()`'s own arrays lead its stage: 8 bytes per
half-edge (`round`, 228 MB) and an 8-byte start per vertex. 32-bit starts
are free (the half-edges number under 2^32); the rest is for "Later".

## Phase 4: generation within a memory budget (Linux)

The engine runs every ready volume at once (`pool_.run(to_run.size(),
...)`, `engine.cpp:738`), so the peak is the sum of as many jobs as there
are threads. Each job already uses every thread through the pool's
nesting, which is why four at once were only 1.4 times faster than four
in a row.

- **`EngineOptions::generation_memory_bytes`**, 0 for no limit (the
  library's default, so tests and benchmarks are as they were). The app
  and `vstudio-cli rebuild --memory <MiB>` set it; half the machine's
  physical memory is a reasonable default for the app. Record the choice
  in the decision.
- **A gate the jobs take from.** A job asks for its estimate before its
  heavy stage and gives it back when its mesh is finished; it waits
  while the total would pass the budget. A request larger than the whole
  budget is let in when nothing else holds any, so one large volume
  always runs. Requests are all or nothing, taken once per job, so two
  waiting jobs can't block each other. A waiting job must wake for a
  cancellation.
- **One job larger than the whole budget is refused** (decision 0046):
  with a budget set, a job whose estimate alone passes it fails with
  `proc.mesh.too_large`, naming a cell that fits, rather than being let in
  when the gate is empty, because past the 2^24 count nothing else stops
  it. Judge it on the first estimate (after classification) where that
  already passes the budget, so it fails before the heavy stage. It is a
  resource limit, not a result: not cached, not in any key. With no
  budget (0) nothing is refused.
- **The estimate** is decision 0046's two steps (stored samples × 8 bytes
  after classification; plus crossed cubes × bytes per crossed cube after
  the clip), and the generator's, since only it knows the stage:
  after the clip, the crossed cube count (a counting pass over the
  samples, a few tenths of a second, which phase 2 runs anyway) times the
  measured bytes per crossed cube of the heaviest stage. Take that figure
  from the benchmark after phases 1 to 3 and note it beside the constant.
  `ContentsGenerator::prepare()` needs a way to reach the gate; the
  engine owns it.
- **Results don't change**: each job is deterministic whatever runs
  beside it, so hashes and `check_determinism` are unaffected.
  `check_determinism` generates twice and holds the first result
  meanwhile; leave that.
- A waiting job holds a worker idle. Running jobs' nested loops still
  use the others. Measure the cost; if it matters, let the waiting
  thread work on other calls' tasks.

Acceptance: `bench-gyroid --volumes 4 --size 60 --cell 0.3 --threads 4`
with a budget of one job's estimate peaks within 1.3 times the
one-volume peak and takes no longer than four runs in a row; with no
budget, peak and time as before; the same output hashes with and without
a budget on 1, 4 and 16 threads; a cancelled evaluation with jobs
waiting returns within 250 ms.

## Phase 5: the GPU path and the weld (Windows desktop for the GPU part)

- **`unmerged_net_gpu()` reads the sums into a second array first**
  (`flat`, `meshing.cpp:473`: 24 bytes a vertex, 509 MB here, beside
  `out.sums`). Read into `out.sums` directly, as the triangles are
  (`static_assert` the layout). Needs `vs_gpu_tests` on a GPU.
- **The GPU declines dense grids near the cap**: any buffer over
  `kMaxBuffer` (1 GiB, `meshing.cpp:318`) is "too large", which the 120
  mm benchmark's sums and triangles nearly reach. A per-slab
  `MeshingBackend::unmerged_net()` feeding phase 2's source would lift
  that and cut VRAM the same way. Only worth building for a machine
  where calibration gives the GPU the unmerged net; the desktop doesn't.
- **`combine()` copies every generated mesh** (`vt.mesh =
  *made->second`, `combine.cpp:39`), and `weld()` then builds the joined
  mesh and a compacted copy of it (`weld.cpp:270`): for one volume, three
  more meshes at the peak and two kept (`CombinedMesh::volumes` and
  `weld.mesh`, which `ShipCheck::combined` holds). Share the generated
  meshes (the contents are already behind a `shared_ptr`) and compact
  the weld in place. Linux; `export`, `ship` and the per-volume 3MF
  writer read `CombinedMesh::volumes`.

## Order, branches and where each can be built

One PR per phase against `main`, in order; 1 before 2 (see phase 1), 3
and 4 independent of each other and of 2. Phases 1 to 4 and the weld
part of 5 build and test on Linux, so a cloud session can do them
(`scripts/cloud-setup.sh` first); none adds a dependency. The GPU part
of 5 needs the desktop.

Each PR: the tests named above; the benchmark's stage table before and
after in `docs/decisions/0045-meshing-memory.md` (one record, a section
per phase, as 0027 and 0028 report theirs); `CLAUDE.md`'s vs_proc,
vs_mesh and vs_eval essentials brought up to date; this file's status
line and the row in `Implementation Plan.md`.

## What is measured and what is estimated

Measured here: the `main` column, the phase 1 column (with the patch as
it is), the one- and four-volume runs, and that the conditional return
copies (a small program; the GPU path itself was not run, there being no
GPU in the container). Estimated from the arrays' sizes: phase 2's 550
to 650 MB, phase 3's figures, and everything in phase 5.

## Later

0. Keep `FieldContents`' samples' hash and grid, not the samples (phase 1
   item 3).
1. `closed_manifold()` without 8 bytes per half-edge.
2. A `VSMESH02` cache file with the compact ids.
3. The app's display meshes: `scene.cpp` copies a mesh's positions to
   FP64 to smooth normals, then keeps positions, normals and indices
   beside the cache's copy and OCCT's.
4. A mesher that never makes the tetrahedral net (one vertex per simple
   cube directly, the collapse only where cubes tangle). It would be
   leaner and faster than any of the above, but the merged vertices'
   sums depend on the order of the collapses, so it can't be shown equal
   to the reference: a new reference, new goldens and a `kEngineVersion`
   bump. A deliberate decision, not part of this plan.
