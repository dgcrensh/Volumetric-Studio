// L1c phase 1: the stages after the merge (stitching, Builder::contain(),
// Builder::finish()) keep less in memory but give exactly the meshes they
// gave before. The digests were generated on main before the change; ids
// are random in these scenes, so a digest numbers them by first appearance.

#include <algorithm>
#include <map>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "curved.hpp"
#include "scenes.hpp"
#include "vs/eval/engine.hpp"
#include "vs/kernel/operations.hpp"
#include "vs/kernel/primitives.hpp"
#include "vs/kernel/queries.hpp"
#include "vs/mesh/tessellate.hpp"
#include "vs/proc/generator.hpp"
#include "vs/proc/mesher.hpp"

using namespace vs;
using namespace vs::proc;

namespace {

const core::ProductSettings kSettings = core::ProductSettings::defaults();

// Positions and indices as they are, ids by order of first appearance.
std::string digest(const mesh::Mesh& m) {
  core::Hasher h;
  h.add(static_cast<std::uint64_t>(m.positions.size()));
  for (const auto& p : m.positions) h.add(p.x).add(p.y).add(p.z);
  h.add(static_cast<std::uint64_t>(m.indices.size()));
  for (const auto i : m.indices) h.add(i);
  std::map<Id, std::uint64_t> numbers;
  const auto number = [&](const Id& id) -> std::uint64_t {
    if (id.is_null()) return 0;
    return numbers.try_emplace(id, numbers.size() + 1).first->second;
  };
  for (const auto& id : m.seam_vertices) h.add(number(id));
  for (const auto& id : m.triangle_volumes) h.add(number(id));
  return h.finalize().to_hex().substr(0, 16);
}

std::string procedural_digest(const model::Project& project, const Id& volume, std::size_t threads) {
  eval::EngineOptions eo;
  eo.threads = threads;
  eval::Engine engine(kSettings, eo);
  install(engine);
  const auto ev = engine.evaluate(project, {});
  INFO(scenes::codes(ev.diagnostics));
  REQUIRE(ev.ok());
  const mesh::Mesh* m = contents_mesh(*ev.find(volume));
  REQUIRE(m != nullptr);
  // Stitched: Builder::finish() wrote seam ids from its list of appended vertices.
  CHECK(std::any_of(m->seam_vertices.begin(), m->seam_vertices.end(),
                    [](const Id& id) { return !id.is_null(); }));
  return digest(*m);
}

void check_digest(const std::string& name, const std::string& got, const std::string& expected) {
  INFO(name);
  CHECK(got == expected);
}

}  // namespace

TEST_CASE("Contents moved inside a concave boundary are what they were before L1c",
          "[proc][mesher]") {
  const auto a = kernel::make_box(core::dbox3::from_min_max({0, 0, 0}, {30, 10, 10}), kSettings);
  const auto b = kernel::make_box(core::dbox3::from_min_max({0, 0, 0}, {10, 30, 10}), kSettings);
  REQUIRE(a);
  REQUIRE(b);
  const auto l = kernel::unite(*a, *b);
  REQUIRE(l);
  const Id id = Id::derive(Id{}, "L");
  const auto vm = mesh::tessellate(*l, {core::SubjectKind::Volume, id, "L"}, {}, kSettings, {});
  REQUIRE(vm.ok());
  const TriangleDistance boundary(vm.mesh, true);
  const core::SubjectRef volume{core::SubjectKind::Volume, id, "L"};
  const auto grid = grid_covering(kernel::bounding_box(*l), 1.3);
  REQUIRE(grid);
  const auto s = sample(*constant_field(-1), *grid);
  for (const std::size_t threads : {1u, 3u, 12u}) {
    eval::ThreadPool pool(threads);
    const auto cm = mesh_contents(s, boundary, {}, volume, &pool);
    REQUIRE(cm.ok());
    CHECK(cm.moved_vertices > 0);
    check_digest("concave " + std::to_string(threads), digest(cm.mesh), "6dfa6eeb2c6bd516");
  }
}

TEST_CASE("Stitched flat seams are what they were before L1c", "[proc][mesher][seam]") {
  Graph g;
  const Id out = g.add("output", "Output", {{"cell_size", Setting(1.3)}});
  const Id all = g.add("field.constant", "All", {{"value", Setting(-1.0)}});
  g.link(all, "field", out, "contents");
  const auto m = scenes::mixed(g, false, scenes::Patch{22, 6, 6, 5});
  const auto sb = scenes::shell_and_ball();
  const auto flange = scenes::mixed(sb.graph, true);
  for (const std::size_t threads : {1u, 3u, 12u}) {
    check_digest("flat " + std::to_string(threads),
                 procedural_digest(m.project, m.procedural, threads),
                 "233ae27746a4dd95");
    check_digest("flange " + std::to_string(threads),
                 procedural_digest(flange.project, flange.procedural, threads), "1a5023d830282fa2");
  }
}

TEST_CASE("Stitched curved seams are what they were before L1c", "[proc][mesher][curved]") {
  for (const bool half : {false, true}) {
    curved::Options o;
    o.half = half;
    auto c = curved::make_curved(o);
    auto& doc = c.project.document;
    model::Volume* p = doc.find_volume(c.sleeve);
    p->parameters.push_back({Id::derive(c.sleeve, "wall"), "wall", feature::Param::of(2)});
    p->seed = 3;
    p->contents = model::ProceduralContents{to_json(scenes::shell_and_ball().graph)};
    doc.find_volume(c.shaft)->contents = curved::fill(o, true);
    for (const std::size_t threads : {1u, 3u, 12u}) {
      check_digest(std::string(half ? "half " : "band ") + std::to_string(threads),
                   procedural_digest(c.project, c.sleeve, threads),
                   half ? "1575f8bb4a3c45a2" : "899a0fcef20066ff");
    }
  }
}
