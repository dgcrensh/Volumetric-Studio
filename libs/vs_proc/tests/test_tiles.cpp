// Sparse tiled sampling (decision 0043): bounds never narrower than the
// field, tiles called one-sided really are, and surface nets on tiles is
// the dense grid's mesh, bit for bit.

#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <random>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "scenes.hpp"
#include "vs/eval/cancel.hpp"
#include "vs/eval/engine.hpp"
#include "vs/eval/thread_pool.hpp"
#include "vs/kernel/operations.hpp"
#include "vs/kernel/primitives.hpp"
#include "vs/mesh/tessellate.hpp"
#include "vs/proc/generator.hpp"
#include "vs/proc/mesher.hpp"
#include "vs/proc/templates.hpp"
#include "vs/proc/tiles.hpp"

using namespace vs;
using namespace vs::proc;
using core::dbox3;
using core::dvec3;

namespace {

const core::ProductSettings kSettings = core::ProductSettings::defaults();

double uniform(std::mt19937_64& rng, double lo, double hi) {
  return std::uniform_real_distribution<double>(lo, hi)(rng);
}

dvec3 point_in(std::mt19937_64& rng, const dbox3& box) {
  return {uniform(rng, box.min.x, box.max.x), uniform(rng, box.min.y, box.max.y),
          uniform(rng, box.min.z, box.max.z)};
}

// A random field tree over about [-10, 20]^3, using every op.
Field random_field(std::mt19937_64& rng, int depth) {
  const dbox3 region = dbox3::from_min_max({-10, -10, -10}, {20, 20, 20});
  const int leaves = 9;
  const int ops = 14;
  const int pick = depth <= 0 ? static_cast<int>(rng() % leaves)
                              : static_cast<int>(rng() % (leaves + ops));
  const auto sub = [&] { return random_field(rng, depth - 1); };
  switch (pick) {
    case 0: return constant_field(uniform(rng, -3, 3));
    case 1: return sphere_field(point_in(rng, region), uniform(rng, 2, 12));
    case 2: return box_field(point_in(rng, region), {uniform(rng, 2, 20), uniform(rng, 2, 20), uniform(rng, 2, 20)});
    case 3: return cylinder_field(point_in(rng, region), {uniform(rng, -1, 1), uniform(rng, -1, 1), 1.0},
                                  uniform(rng, 1, 6), uniform(rng, 4, 30));
    case 4: return plane_field(point_in(rng, region), {uniform(rng, -1, 1), 1.0, uniform(rng, -1, 1)});
    case 5: return half_space_field(point_in(rng, region), {1.0, uniform(rng, -1, 1), uniform(rng, -1, 1)});
    case 6: return tpms_field(static_cast<TpmsSurface>(rng() % 3), uniform(rng, 3, 9), point_in(rng, region),
                              uniform(rng, 0.4, 1.5));
    case 7: return lattice_field(static_cast<LatticeCell>(rng() % 3), uniform(rng, 3, 9), point_in(rng, region),
                                 uniform(rng, 0.4, 1.5));
    case 8: {
      auto frames = std::make_shared<FrameSet>();
      const int n = 2 + static_cast<int>(rng() % 12);
      for (int i = 0; i < n; ++i) {
        core::ftransform t;
        t.translation = core::to_fp32(point_in(rng, region));
        frames->frames.push_back(t);
      }
      return voronoi_field(*frames, uniform(rng, 0.3, 1.5));
    }
    case 9: return union_field(sub(), sub());
    case 10: return intersection_field(sub(), sub());
    case 11: return difference_field(sub(), sub());
    case 12: return smooth_union_field(sub(), sub(), uniform(rng, 0.5, 4));
    case 13: return smooth_intersection_field(sub(), sub(), uniform(rng, 0.5, 4));
    case 14: return smooth_difference_field(sub(), sub(), uniform(rng, 0.5, 4));
    case 15: return offset_field(sub(), uniform(rng, -3, 3));
    case 16: return shell_field(sub(), uniform(rng, 0.5, 3));
    case 17: return negate_field(sub());
    case 18: return abs_field(sub());
    case 19: return add_field(sub(), sub());
    case 20: return multiply_field(sub(), constant_field(uniform(rng, -2, 2)));
    case 21: return scale_field(sub(), uniform(rng, -2, 2));
    default: {
      const double lo = uniform(rng, -5, 0);
      return clamp_field(sub(), lo, lo + uniform(rng, 0, 8));
    }
  }
}

std::shared_ptr<const TriangleDistance> box_boundary(const dbox3& box) {
  const auto solid = kernel::make_box(box, kSettings);
  REQUIRE(solid);
  const auto vm = mesh::tessellate(*solid, {core::SubjectKind::Volume, core::Id::random(), "b"}, {}, kSettings, {});
  REQUIRE(vm.ok());
  return std::make_shared<const TriangleDistance>(vm.mesh, true);
}

std::shared_ptr<const TriangleDistance> l_boundary() {
  const auto a = kernel::make_box(dbox3::from_min_max({-8, -8, -6}, {18, 2, 9}), kSettings);
  const auto b = kernel::make_box(dbox3::from_min_max({-8, -8, -6}, {2, 17, 9}), kSettings);
  REQUIRE(a);
  REQUIRE(b);
  const auto l = kernel::unite(*a, *b);
  REQUIRE(l);
  const auto vm = mesh::tessellate(*l, {core::SubjectKind::Volume, core::Id::random(), "L"}, {}, kSettings, {});
  REQUIRE(vm.ok());
  return std::make_shared<const TriangleDistance>(vm.mesh, true);
}

// Every tile that isn't stored has samples of one class over its closed box.
void check_classes(const TileLayout& l, const SampledField& clipped) {
  for (std::uint32_t tz = 0; tz < l.tiles[2]; ++tz) {
    for (std::uint32_t ty = 0; ty < l.tiles[1]; ++ty) {
      for (std::uint32_t tx = 0; tx < l.tiles[0]; ++tx) {
        const TileState s = l.state[l.tile_index(tx, ty, tz)];
        if (s == TileState::Stored) continue;
        int inside = 0, outside = 0;
        for (std::uint32_t k = l.begin(tz); k <= std::min(l.end(2, tz), l.grid.nz - 1); ++k) {
          for (std::uint32_t j = l.begin(ty); j <= std::min(l.end(1, ty), l.grid.ny - 1); ++j) {
            for (std::uint32_t i = l.begin(tx); i <= std::min(l.end(0, tx), l.grid.nx - 1); ++i) {
              (clipped.at(i, j, k) < 0.0f ? inside : outside) += 1;
            }
          }
        }
        INFO("tile " << tx << ", " << ty << ", " << tz << " state " << static_cast<int>(s));
        CHECK((inside == 0 || outside == 0));
        if (s == TileState::Outside) CHECK(inside == 0);
        if (s == TileState::Inside) CHECK(outside == 0);
      }
    }
  }
}

void check_values(const TiledSamples& tiled, const SampledField& dense) {
  const GridSpec& g = dense.grid;
  std::size_t evaluated = 0;
  for (std::uint32_t k = 0; k < g.nz; ++k) {
    for (std::uint32_t j = 0; j < g.ny; ++j) {
      for (std::uint32_t i = 0; i < g.nx; ++i) {
        if (!tiled.has(i, j, k)) continue;
        ++evaluated;
        const float a = tiled.at(i, j, k);
        const float b = dense.at(i, j, k);
        if (!(a == b || (std::isnan(a) && std::isnan(b)))) {
          FAIL("sample " << i << ", " << j << ", " << k << ": " << a << " tiled, " << b << " dense");
        }
      }
    }
  }
  CHECK(evaluated == tiled.layout->evaluated);
}

}  // namespace

TEST_CASE("Field bounds hold every value over the box", "[proc][tiles]") {
  std::mt19937_64 rng(43);
  for (int c = 0; c < 400; ++c) {
    const Field f = random_field(rng, 3);
    const dvec3 lo = point_in(rng, dbox3::from_min_max({-12, -12, -12}, {22, 22, 22}));
    const dvec3 size{uniform(rng, 0, 9), uniform(rng, 0, 9), uniform(rng, 0, 9)};
    const dbox3 box = dbox3::from_min_max(lo, lo + size);
    const FieldBound b = f->bound(box);
    CHECK_FALSE(std::isnan(b.lo));
    CHECK_FALSE(std::isnan(b.hi));
    CHECK(b.lo <= b.hi);
    for (int s = 0; s < 200; ++s) {
      const dvec3 p = s < 8 ? dvec3{(s & 1) ? box.max.x : box.min.x, (s & 2) ? box.max.y : box.min.y,
                                    (s & 4) ? box.max.z : box.min.z}
                            : point_in(rng, box);
      const double v = f->eval(p);
      if (std::isnan(v)) continue;
      const double slack = 1e-9 * (1.0 + std::abs(v));
      if (!(v >= b.lo - slack && v <= b.hi + slack)) {
        FAIL("case " << c << ": " << v << " outside [" << b.lo << ", " << b.hi << "]");
      }
    }
  }
}

TEST_CASE("Tiles called one-sided are, and tiled nets equal dense ones", "[proc][tiles]") {
  std::mt19937_64 rng(4300);
  const std::vector<std::shared_ptr<const TriangleDistance>> boundaries = {
      nullptr, box_boundary(dbox3::from_min_max({-9, -7, -5}, {17, 12, 10})), l_boundary()};
  eval::ThreadPool pool(3);
  std::size_t stored = 0, tiles = 0;
  for (int c = 0; c < 90; ++c) {
    const auto& boundary = boundaries[static_cast<std::size_t>(c) % boundaries.size()];
    const Field f = random_field(rng, 2 + c % 3);
    const dbox3 box = boundary != nullptr ? boundary->bounds()
                                          : dbox3::from_min_max({-10, -9, -8}, {uniform(rng, 8, 20), 15, 12});
    const auto lattice = lattice_covering(box, uniform(rng, 0.35, 0.8));
    REQUIRE(lattice);
    TileOptions options;
    options.boundary = boundary.get();
    options.inset = kContentsInset;
    const auto layout = classify_tiles(*f, *lattice, options, c % 2 == 0 ? &pool : nullptr);
    REQUIRE(layout);
    const TileLayout& l = **layout;
    stored += l.stored_tiles;
    tiles += l.state.size();

    const SampledField dense = sample_cpu(*f, *lattice);
    const SampledField clipped =
        boundary != nullptr ? clip_to_boundary_cpu(dense, *boundary, kContentsInset) : dense;
    INFO("case " << c);
    check_classes(l, clipped);

    const TiledSamples tiled = sample_tiles(*f, *layout, c % 3 == 0 ? &pool : nullptr);
    check_values(tiled, dense);
    const TiledSamples tiled_clipped =
        boundary != nullptr ? clip_to_boundary(tiled, *boundary, kContentsInset, &pool) : tiled;
    check_values(tiled_clipped, clipped);

    const UnmergedNet a = unmerged_net_cpu(clipped);
    const UnmergedNet b = unmerged_net(tiled_clipped, c % 2 == 1 ? &pool : nullptr);
    CHECK(a == b);
    const FieldMesh ma = surface_nets(clipped);
    const FieldMesh mb = surface_nets(tiled_clipped, &pool);
    CHECK(ma.positions == mb.positions);
    CHECK(ma.triangles == mb.triangles);
  }
  // The boundaries make most tiles one-sided; something must be skipped.
  CHECK(stored < tiles);
}

TEST_CASE("Tiled contents meshes equal dense ones", "[proc][tiles]") {
  // A gyroid sheet in an L, and a sphere's skin in a box: the generator's
  // path (clip, nets, containment moves) from both kinds of samples.
  const auto l = l_boundary();
  const auto box = box_boundary(dbox3::from_min_max({-10, -10, -10}, {14, 12, 11}));
  const core::SubjectRef volume{core::SubjectKind::Volume, core::Id::random(), "V"};
  struct Case {
    Field field;
    std::shared_ptr<const TriangleDistance> boundary;
    double cell;
  };
  const std::vector<Case> cases = {
      {tpms_field(TpmsSurface::Gyroid, 6, {0, 0, 0}, 0.8), l, 0.4},
      {shell_field(sphere_field({2, 1, 0.5}, 9.5), 1.0), box, 0.3},
      {union_field(shell_field(mesh_signed_field(box), 1.2),
                   intersection_field(lattice_field(LatticeCell::Bcc, 5, {0, 0, 0}, 0.9), mesh_signed_field(box))),
       box, 0.35},
  };
  for (std::size_t c = 0; c < cases.size(); ++c) {
    INFO("case " << c);
    const auto lattice = lattice_covering(cases[c].boundary->bounds(), cases[c].cell);
    REQUIRE(lattice);
    const SampledField dense = sample_cpu(*cases[c].field, *lattice);
    const ContentsMesh a = mesh_contents(dense, *cases[c].boundary, {}, volume);
    TileOptions options;
    options.boundary = cases[c].boundary.get();
    options.inset = kContentsInset;
    for (const std::size_t threads : {1u, 3u, 12u}) {
      eval::ThreadPool pool(threads);
      const auto layout = classify_tiles(*cases[c].field, *lattice, options, &pool);
      REQUIRE(layout);
      const TiledSamples tiled = sample_tiles(*cases[c].field, *layout, &pool);
      const ContentsMesh b = mesh_contents(tiled, *cases[c].boundary, {}, volume, &pool);
      CHECK(a.mesh == b.mesh);
      CHECK(a.moved_vertices == b.moved_vertices);
      CHECK(b.ok());
      if (c == 1) CHECK((*layout)->stored_tiles < (*layout)->state.size());
    }
  }
}

TEST_CASE("Every tile stored is the dense grid", "[proc][tiles]") {
  const auto lattice = lattice_covering(dbox3::from_min_max({0, 0, 0}, {20, 13, 7}), 0.5);
  REQUIRE(lattice);
  const Field f = tpms_field(TpmsSurface::Diamond, 7, {1, 2, 3}, 1.0);
  const SampledField dense = sample_cpu(*f, *lattice);
  const TiledSamples tiled = to_tiles(dense);
  CHECK(tiled.layout->evaluated == dense.grid.size());
  CHECK(tiled.values.size() == dense.grid.size());
  check_values(tiled, dense);
  // A TPMS has no bound: classification stores everything, no halo.
  const auto layout = classify_tiles(*f, *lattice);
  REQUIRE(layout);
  CHECK((*layout)->stored_tiles == (*layout)->state.size());
  CHECK((*layout)->values == dense.grid.size());
  CHECK(sample_tiles(*f, *layout).hash() == tiled.hash());
  CHECK(unmerged_net(tiled) == unmerged_net_cpu(dense));
}

TEST_CASE("The sample cap counts stored samples", "[proc][tiles]") {
  // A thin skin in a 100 mm box at 0.25 mm: 64.5 million lattice points,
  // nearly four times the dense cap, but only the tiles along the skin are stored.
  const dbox3 b = dbox3::from_min_max({0, 0, 0}, {100, 100, 100});
  CHECK_FALSE(grid_covering(b, 0.25));
  const auto lattice = lattice_covering(b, 0.25);
  REQUIRE(lattice);
  CHECK(lattice->size() > 3 * kMaxGridSamples);
  const auto boundary = box_boundary(b);
  const Field skin = shell_field(mesh_signed_field(boundary), 1.2);
  TileOptions options;
  options.boundary = boundary.get();
  options.inset = kContentsInset;
  eval::ThreadPool pool(4);
  const auto layout = classify_tiles(*skin, *lattice, options, &pool);
  REQUIRE(layout);
  CHECK((*layout)->values < kMaxGridSamples);
  // An unbounded infill fills the box: refused, naming the cap.
  const auto full = classify_tiles(*union_field(skin, tpms_field(TpmsSurface::Gyroid, 8, {}, 0.8)), *lattice,
                                   options, &pool);
  REQUIRE_FALSE(full);
  CHECK(full.error().code == "proc.sample.too_large");
  // And the lattice itself has a limit.
  CHECK(lattice_covering(dbox3::from_min_max({0, 0, 0}, {2000, 2000, 2000}), 0.25).error().code ==
        "proc.sample.too_large");
  CHECK(lattice_covering(dbox3{}, 1.0).error().code == "proc.sample.empty");
}

TEST_CASE("Classifying and sampling tiles stop when cancelled", "[proc][tiles]") {
  const auto lattice = lattice_covering(dbox3::from_min_max({0, 0, 0}, {30, 30, 30}), 0.3);
  REQUIRE(lattice);
  const Field f = sphere_field({15, 15, 15}, 10);
  eval::CancellationToken cancel;
  cancel.cancel();
  const auto none = classify_tiles(*f, *lattice, {}, nullptr, &cancel);
  REQUIRE(none);
  CHECK(*none == nullptr);
  const auto layout = classify_tiles(*f, *lattice);
  REQUIRE(layout);
  bool cancelled = false;
  (void)sample_tiles(*f, *layout, nullptr, &cancel, &cancelled);
  CHECK(cancelled);
  CHECK(unmerged_net(TiledSamples{}, nullptr, &cancel) == UnmergedNet{});
}

namespace {

// Backends that do exactly what the CPU does, counting what they took.
struct CpuSampling final : SamplingBackend {
  std::atomic<int> grids{0};
  bool sample(const FieldExpr& field, const GridSpec& grid, std::vector<float>& values,
              const eval::CancellationToken* cancel, bool* cancelled) override {
    ++grids;
    values = sample_cpu(field, grid, nullptr, cancel, cancelled).values;
    return true;
  }
};
struct CpuMeshing final : MeshingBackend {
  std::atomic<int> nets{0};
  bool clip(const SampledField& samples, const TriangleDistance& boundary, double inset,
            std::vector<float>& values) override {
    values = clip_to_boundary_cpu(samples, boundary, inset).values;
    return true;
  }
  bool unmerged_net(const SampledField& samples, UnmergedNet& net) override {
    ++nets;
    net = unmerged_net_cpu(samples);
    return true;
  }
};

}  // namespace

TEST_CASE("The engine's results don't depend on backends taking whole grids", "[proc][tiles][engine]") {
  // The gyroid fills its box, so with backends installed it goes through
  // them densely; the shell and ball doesn't, and stays tiled. Every
  // output hash (meshes and kept samples) is the same either way.
  TemplateOptions o;
  o.cell_size = 0.6;
  const auto gyroid = make_template("gyroid_infill", o);
  REQUIRE(gyroid);
  const auto scene = scenes::mixed(*gyroid);
  auto plain = [&] {
    eval::Engine engine(kSettings);
    install(engine);
    return engine.evaluate(scene.project);
  }();
  REQUIRE(plain.ok());
  auto sampling = std::make_shared<CpuSampling>();
  auto meshing = std::make_shared<CpuMeshing>();
  set_sampling_backend(sampling);
  set_meshing_backend(meshing);
  eval::Engine engine(kSettings);
  install(engine);
  const auto through = engine.evaluate(scene.project);
  set_sampling_backend(nullptr);
  set_meshing_backend(nullptr);
  REQUIRE(through.ok());
  CHECK(sampling->grids >= 1);
  CHECK(meshing->nets >= 1);
  CHECK(through.output_hash() == plain.output_hash());
  const FieldContents* a = field_contents(*plain.find(scene.procedural));
  const FieldContents* b = field_contents(*through.find(scene.procedural));
  REQUIRE(a != nullptr);
  REQUIRE(b != nullptr);
  CHECK(a->samples.hash() == b->samples.hash());
}
