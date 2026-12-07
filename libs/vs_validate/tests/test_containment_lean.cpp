// Mesh containment against a concave boundary, which takes the octree path
// (L1c phase 1: samples are worked out from the mesh when read, not stored).
// The expected numbers were generated on main before the change.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "vs/kernel/operations.hpp"
#include "vs/kernel/primitives.hpp"
#include "vs/validate/containment.hpp"

using namespace vs::validate;
using vs::core::dbox3;
using vs::core::dvec3;
using vs::core::fvec3;

namespace {

const auto kSettings = vs::core::ProductSettings::defaults();
const vs::core::SubjectRef kVolume{vs::core::SubjectKind::Volume, vs::core::Id::random(), "Part"};

vs::kernel::Solid box(dvec3 lo, dvec3 hi) {
  auto b = vs::kernel::make_box(dbox3::from_min_max(lo, hi), kSettings);
  REQUIRE(b.ok());
  return *b;
}

// A 100 mm cube without its x, y > 50 corner.
vs::kernel::Solid l_boundary() {
  auto l = vs::kernel::cut(box({0, 0, 0}, {100, 100, 100}), box({50, 50, -1}, {101, 101, 101}));
  REQUIRE(l.ok());
  return *l;
}

// Layers of grid triangles across the L, `spacing` apart in x and y; every
// `poke`th vertex of the first layer moved into the notch (0: none).
struct LMesh {
  std::vector<fvec3> positions;
  std::vector<std::uint32_t> indices;
  MeshView view() const { return {positions, indices, {}}; }
};
LMesh l_mesh(float spacing, int layers, std::size_t poke) {
  LMesh m;
  const int n = static_cast<int>(98.0f / spacing);
  for (int k = 0; k < layers; ++k) {
    const float z = 1.0f + 98.0f * static_cast<float>(k) / static_cast<float>(layers);
    const auto base = static_cast<std::uint32_t>(m.positions.size());
    for (int j = 0; j <= n; ++j) {
      for (int i = 0; i <= n; ++i) {
        m.positions.push_back({1.0f + spacing * static_cast<float>(i),
                               1.0f + spacing * static_cast<float>(j), z});
      }
    }
    const auto at = [&](int i, int j) { return base + static_cast<std::uint32_t>(j * (n + 1) + i); };
    const auto inside = [&](int i, int j) {
      const fvec3 p = m.positions[at(i, j)];
      return p.x <= 49.0f || p.y <= 49.0f;
    };
    for (int j = 0; j < n; ++j) {
      for (int i = 0; i < n; ++i) {
        if (!inside(i, j) || !inside(i + 1, j) || !inside(i, j + 1) || !inside(i + 1, j + 1)) continue;
        m.indices.insert(m.indices.end(), {at(i, j), at(i + 1, j), at(i + 1, j + 1)});
        m.indices.insert(m.indices.end(), {at(i, j), at(i + 1, j + 1), at(i, j + 1)});
      }
    }
    // Grid points in the notch belong to no triangle; park them in the arm.
    for (std::size_t v = base; v < m.positions.size(); ++v) {
      fvec3& p = m.positions[v];
      if (p.x > 49.0f && p.y > 49.0f) p = {p.x, 1.0f, p.z};
    }
    if (k == 0 && poke != 0) {
      for (std::size_t v = base; v < m.positions.size(); v += poke) {
        const fvec3 p = m.positions[v];
        if (p.x <= 49.0f && p.y <= 49.0f) m.positions[v] = {50.0f + p.x, 50.0f + p.y, p.z};
      }
    }
  }
  return m;
}

ParallelFor threads_for(unsigned threads) {
  return [threads](std::size_t n, const std::function<void(std::size_t)>& task) {
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t) {
      pool.emplace_back([&] {
        for (std::size_t k = next++; k < n; k = next++) task(k);
      });
    }
    for (auto& t : pool) t.join();
  };
}

}  // namespace

TEST_CASE("Mesh containment in a concave boundary is what it was before L1c",
          "[validate][containment][mesh]") {
  const auto boundary = l_boundary();
  const LMesh m = l_mesh(2.0f, 6, 37);
  const auto serial = check_containment(boundary, m.view(), kVolume, kSettings);
  CHECK_FALSE(serial.contained);
  CHECK(serial.outside_points == 29);
  CHECK(serial.reach == 43.0);
  CHECK(serial.region.min == dvec3{51, 51, 1});
  CHECK(serial.region.max == dvec3{99, 99, 1});
  for (const unsigned threads : {1u, 3u, 12u}) {
    const auto r = check_containment(boundary, m.view(), kVolume, kSettings, threads_for(threads));
    CHECK(r.contained == serial.contained);
    CHECK(r.outside_points == serial.outside_points);
    CHECK(r.reach == serial.reach);
    CHECK(r.region.min == serial.region.min);
    CHECK(r.region.max == serial.region.max);
  }
  const auto clean = check_containment(boundary, l_mesh(2.0f, 6, 0).view(), kVolume, kSettings);
  CHECK(clean.contained);
}

TEST_CASE("Timing: mesh containment in a concave boundary", "[.scaling][containment]") {
  const auto boundary = l_boundary();
  const LMesh m = l_mesh(0.25f, 12, 0);
  const auto start = std::chrono::steady_clock::now();
  const auto r = check_containment(boundary, m.view(), kVolume, kSettings, threads_for(4));
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  std::printf("%zu triangles, %zu vertices: %.0f ms, contained %d\n", m.indices.size() / 3,
              m.positions.size(), ms, r.contained ? 1 : 0);
  CHECK(r.contained);
}
