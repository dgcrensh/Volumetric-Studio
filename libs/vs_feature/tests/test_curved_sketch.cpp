// Revolves name their side faces, and sketches sit on curved faces on the
// plane touching them at a spot (decision 0043).

#include <cmath>
#include <numbers>
#include <string>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "parts.hpp"
#include "vs/feature/rebuild.hpp"
#include "vs/feature/serialize.hpp"
#include "vs/kernel/check.hpp"
#include "vs/kernel/queries.hpp"

using namespace vs::feature;
using Catch::Approx;
using parts::kSettings;
using vs::core::dvec2;
using vs::core::dvec3;
using vs::sketch::Sketch;

namespace {

constexpr double kPi = std::numbers::pi;

RebuildResult rebuilt(const FeatureTree& tree) {
  auto r = rebuild(tree, kSettings);
  INFO(parts::codes(r.diagnostics));
  REQUIRE(r.ok());
  CHECK(vs::kernel::check_validity(r.body).empty());
  return r;
}

const NamedFace* named(const FeatureResult& r, std::string_view name) {
  for (const auto& f : r.faces) {
    if (f.name == name) return &f;
  }
  return nullptr;
}

std::string side(const Id& curve) { return "side:" + curve.to_string(); }

double radial(const dvec3& p) { return std::hypot(p.x, p.z); }

// A tube about +Y: the rectangle x 10..20, y 0..40 on XY, turned a full
// turn (or `angle`). Lines: l[0] bottom, l[1] outer, l[2] top, l[3] inner.
struct Tube {
  FeatureTree tree;
  parts::Rect rect;
  Id sketch, revolve;
};
Tube tube(double angle = 2 * kPi) {
  Tube t;
  Sketch s;
  t.rect = parts::add_rectangle(s, {10, 0}, {20, 40});
  t.sketch = t.tree.add(SketchFeature{s, PrincipalPlane::XY});
  RevolveFeature rv;
  rv.sketch = t.sketch;
  rv.axis = PrincipalAxis::Y;
  rv.angle = Param::of(angle);
  t.revolve = t.tree.add(rv);
  return t;
}

// A disc of radius 3 at the sketch origin.
Sketch disc(double radius = 3) {
  Sketch s;
  s.add_circle(dvec2{0, 0}, radius);
  return s;
}

Id extrude(FeatureTree& tree, const Id& sketch, double depth, Operation op) {
  ExtrudeFeature e;
  e.sketch = sketch;
  e.depth = Param::of(depth);
  e.operation = op;
  return tree.add(e);
}

}  // namespace

TEST_CASE("A revolve names the faces its curves turn into", "[feature][revolve][curved]") {
  auto t = tube();
  const auto r = rebuilt(t.tree);
  const auto& rv = *r.find(t.revolve);

  const auto* outer = named(rv, side(t.rect.l[1]));
  REQUIRE(outer != nullptr);
  REQUIRE(outer->cylinder);
  CHECK(outer->cylinder->radius == Approx(20));
  CHECK_FALSE(outer->cylinder->inward);
  CHECK_FALSE(outer->source.face.is_empty());

  const auto* inner = named(rv, side(t.rect.l[3]));
  REQUIRE(inner != nullptr);
  REQUIRE(inner->cylinder);
  CHECK(inner->cylinder->radius == Approx(10));
  CHECK(inner->cylinder->inward);

  // Lines across the axis turn into flat rings.
  const auto* top = named(rv, side(t.rect.l[2]));
  REQUIRE(top != nullptr);
  CHECK_FALSE(top->curved());
  CHECK(top->plane.normal.y == Approx(1));
  const auto* bottom = named(rv, side(t.rect.l[0]));
  REQUIRE(bottom != nullptr);
  CHECK(bottom->plane.normal.y == Approx(-1));

  // A full turn has no flat ends.
  CHECK(named(rv, "start") == nullptr);
}

TEST_CASE("A sketch on a revolve's cylinder lies on its tangent plane",
          "[feature][revolve][curved]") {
  auto t = tube();
  const Id on_side =
      t.tree.add(SketchFeature{disc(), FaceRef{t.revolve, side(t.rect.l[1])},
                               FaceSpot{Param::of(0.25), Param::of(0.5)}});
  const auto r = rebuilt(t.tree);
  const auto& plane = *r.find(on_side)->plane;
  // On the outer wall, half way up, the normal straight out of it.
  CHECK(radial(plane.origin) == Approx(20));
  CHECK(plane.origin.y == Approx(20));
  const dvec3 n = plane.normal();
  CHECK(dot(n, normalize(dvec3{plane.origin.x, 0, plane.origin.z})) == Approx(1));
  // x goes round the axis, y along it.
  CHECK(std::abs(plane.x_axis.y) == Approx(0).margin(1e-9));
  CHECK(std::abs(plane.y_axis.y) == Approx(1));

  // u runs round from the profile: a quarter turn apart for 0 and 0.25.
  auto zero = t.tree;
  zero.find(on_side)->as<SketchFeature>()->spot.u = Param::of(0);
  const auto r0 = rebuilt(zero);
  const auto& p0 = *r0.find(on_side)->plane;
  CHECK(radial(p0.origin) == Approx(20));
  CHECK(dot(normalize(dvec3{p0.origin.x, 0, p0.origin.z}),
            normalize(dvec3{plane.origin.x, 0, plane.origin.z})) == Approx(0).margin(1e-9));
  CHECK(p0.origin.x == Approx(20));  // u = 0 is the profile itself
}

TEST_CASE("A hole cut from a sketch on a curved wall goes into the wall",
          "[feature][revolve][curved]") {
  auto t = tube();
  const double before = parts::volume(rebuilt(t.tree).body);
  const Id sk = t.tree.add(SketchFeature{disc(), FaceRef{t.revolve, side(t.rect.l[1])},
                                         FaceSpot{Param::of(0.1), Param::of(0.5)}});
  extrude(t.tree, sk, 5, Operation::Cut);
  const double after = parts::volume(rebuilt(t.tree).body);
  // A 3 mm disc 5 mm deep from the tangent plane: a little less than the
  // full cylinder, because the wall curves away from the plane.
  const double full = kPi * 9 * 5;
  CHECK(before - after < full);
  CHECK(before - after > full * 0.9);
}

TEST_CASE("A boss on a sphere stands straight out of it", "[feature][revolve][curved]") {
  // A half disc of radius 30 turned about +Y: a ball.
  FeatureTree tree;
  Sketch s;
  const Id centre = s.add_point({0, 0});
  const Id south = s.add_point({0, -30});
  const Id north = s.add_point({0, 30});
  const Id arc = s.add_arc(centre, south, north);
  s.add_line(north, south);
  const Id sketch = tree.add(SketchFeature{s, PrincipalPlane::XY});
  RevolveFeature rv;
  rv.sketch = sketch;
  rv.axis = PrincipalAxis::Y;
  const Id ball = tree.add(rv);

  auto r = rebuilt(tree);
  const auto* skin = named(*r.find(ball), side(arc));
  REQUIRE(skin != nullptr);
  REQUIRE(skin->samples.size() == 3);
  CHECK_FALSE(skin->cylinder);
  for (const auto& sp : skin->samples) {
    CHECK(length(sp.point) == Approx(30));
    CHECK(dot(sp.normal, normalize(sp.point)) == Approx(1));
  }

  const Id on_ball = tree.add(SketchFeature{disc(4), FaceRef{ball, side(arc)},
                                            FaceSpot{Param::of(0.3), Param::of(0.7)}});
  const Id boss = extrude(tree, on_ball, 10, Operation::Add);
  r = rebuilt(tree);
  const auto& plane = *r.find(on_ball)->plane;
  CHECK(length(plane.origin) == Approx(30));
  CHECK(dot(plane.normal(), normalize(plane.origin)) == Approx(1));
  CHECK(r.find(boss)->ok());
  CHECK(parts::volume(r.body) > 4.0 / 3.0 * kPi * 30 * 30 * 30);
}

TEST_CASE("A cone's side is named by samples and can be sketched on",
          "[feature][revolve][curved]") {
  // A trapezoid: radius 20 at y = 0 down to 10 at y = 30, on the axis.
  FeatureTree tree;
  Sketch s;
  const Id a = s.add_point({0, 0});
  const Id b = s.add_point({20, 0});
  const Id c = s.add_point({10, 30});
  const Id d = s.add_point({0, 30});
  s.add_line(a, b);
  const Id slope = s.add_line(b, c);
  s.add_line(c, d);
  s.add_line(d, a);
  const Id sketch = tree.add(SketchFeature{s, PrincipalPlane::XY});
  RevolveFeature rv;
  rv.sketch = sketch;
  rv.axis = PrincipalAxis::Y;
  const Id cone = tree.add(rv);
  const Id on_cone = tree.add(SketchFeature{disc(2), FaceRef{cone, side(slope)}});
  const auto r = rebuilt(tree);
  const auto* face = named(*r.find(cone), side(slope));
  REQUIRE(face != nullptr);
  CHECK(face->samples.size() == 3);
  const auto& plane = *r.find(on_cone)->plane;
  // Half way up the slope, the normal tilted up by the slope's angle.
  CHECK(plane.origin.y == Approx(15));
  CHECK(radial(plane.origin) == Approx(15));
  const dvec3 n = plane.normal();
  CHECK(n.y == Approx(10 / std::hypot(10.0, 30.0)));
}

TEST_CASE("A sketch on a curved face follows its parameters", "[feature][revolve][curved]") {
  auto t = tube();
  const Id on_side = t.tree.add(SketchFeature{disc(), FaceRef{t.revolve, side(t.rect.l[1])}});
  auto r = rebuilt(t.tree);
  CHECK(radial(r.find(on_side)->plane->origin) == Approx(20));
  // Widen the tube: the sketch moves out with the wall.
  auto* sk = t.tree.find(t.sketch)->as<SketchFeature>();
  sk->sketch.set_point(t.rect.p[1], {25, 0});
  sk->sketch.set_point(t.rect.p[2], {25, 40});
  r = rebuilt(t.tree);
  CHECK(radial(r.find(on_side)->plane->origin) == Approx(25));
}

TEST_CASE("A cut revolve's faces face out of the material", "[feature][revolve][curved]") {
  // An 80 x 30 x 80 block with a ring of square section cut about +Y.
  FeatureTree tree;
  Sketch block;
  parts::add_rectangle(block, {-40, -40}, {40, 40});
  const Id block_sketch = tree.add(SketchFeature{block, PrincipalPlane::ZX});
  const Id base = extrude(tree, block_sketch, 30, Operation::Add);
  (void)base;
  Sketch ring;
  const auto rect = parts::add_rectangle(ring, {10, 10}, {20, 20});
  const Id ring_sketch = tree.add(SketchFeature{ring, PrincipalPlane::XY});
  RevolveFeature rv;
  rv.sketch = ring_sketch;
  rv.axis = PrincipalAxis::Y;
  rv.operation = Operation::Cut;
  const Id groove = tree.add(rv);
  const Id on_wall = tree.add(SketchFeature{disc(2), FaceRef{groove, side(rect.l[1])}});
  const auto r = rebuilt(tree);
  const auto* wall = named(*r.find(groove), side(rect.l[1]));
  REQUIRE(wall != nullptr);
  REQUIRE(wall->cylinder);
  // The groove's outer wall faces the axis, into the groove.
  CHECK(wall->cylinder->inward);
  CHECK(wall->source.reversed);
  const auto& plane = *r.find(on_wall)->plane;
  CHECK(radial(plane.origin) == Approx(20));
  CHECK(dot(plane.normal(), normalize(dvec3{plane.origin.x, 0, plane.origin.z})) == Approx(-1));
}

TEST_CASE("A sketch on an extruded cylinder's side", "[feature][curved]") {
  FeatureTree tree;
  Sketch s;
  const Id circle = s.add_circle(dvec2{0, 0}, 15);
  const Id sketch = tree.add(SketchFeature{s, PrincipalPlane::XY});
  const Id post = extrude(tree, sketch, 40, Operation::Add);
  const Id on_side = tree.add(SketchFeature{disc(2), FaceRef{post, side(circle)}});
  const auto r = rebuilt(tree);
  const auto& plane = *r.find(on_side)->plane;
  CHECK(std::hypot(plane.origin.x, plane.origin.y) == Approx(15));
  CHECK(plane.origin.z == Approx(20));
  CHECK(plane.normal().z == Approx(0).margin(1e-9));
}

TEST_CASE("Spots outside the face and curved faces for datums are refused",
          "[feature][curved]") {
  auto t = tube();
  const Id bad = t.tree.add(SketchFeature{disc(), FaceRef{t.revolve, side(t.rect.l[1])},
                                          FaceSpot{Param::of(1.5), Param::of(0.5)}});
  DatumPlaneFeature datum{PlaneOffset{FaceRef{t.revolve, side(t.rect.l[1])}, Param::of(5)}};
  const Id offset = t.tree.add(datum);
  const auto r = rebuild(t.tree, kSettings);
  REQUIRE(r.find(bad)->diagnostics.size() > 0);
  CHECK(r.find(bad)->diagnostics[0].code == "feature.sketch.bad_spot");
  REQUIRE(r.find(offset)->diagnostics.size() > 0);
  CHECK(r.find(offset)->diagnostics[0].code == "feature.reference.wrong_kind");
}

TEST_CASE("A sketch's spot round-trips and stays out of files when unset",
          "[feature][curved][serialize]") {
  auto t = tube();
  t.tree.add(SketchFeature{disc(), FaceRef{t.revolve, side(t.rect.l[1])},
                           FaceSpot{Param::of(0.25), Param::expr("1/2")}});
  const std::string json = to_json(t.tree);
  CHECK(json.find("\"spot\"") != std::string::npos);
  auto back = feature_tree_from_json(json);
  REQUIRE(back);
  CHECK(*back == t.tree);
  CHECK(to_json(tube().tree).find("\"spot\"") == std::string::npos);
}

TEST_CASE("A partial revolve names its sides and its flat ends", "[feature][revolve][curved]") {
  auto t = tube(kPi / 2);
  const Id low = t.tree.add(SketchFeature{disc(1), FaceRef{t.revolve, side(t.rect.l[1])},
                                          FaceSpot{Param::of(0.5), Param::of(0.1)}});
  const auto r = rebuilt(t.tree);
  const auto& rv = *r.find(t.revolve);
  CHECK(named(rv, "start") != nullptr);
  CHECK(named(rv, "end") != nullptr);
  const auto* outer = named(rv, side(t.rect.l[1]));
  REQUIRE(outer != nullptr);
  REQUIRE(outer->cylinder);
  const auto& plane = *r.find(low)->plane;
  // Half way round the quarter turn (an eighth), a tenth of the way along
  // the wall, which runs up the axis as the profile's line does.
  CHECK(radial(plane.origin) == Approx(20));
  CHECK(std::abs(plane.origin.x) == Approx(std::abs(plane.origin.z)));
  CHECK(plane.origin.y == Approx(4));
}
