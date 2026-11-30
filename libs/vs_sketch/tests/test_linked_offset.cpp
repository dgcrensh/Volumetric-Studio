// Linked offsets (decision 0044): the constraints hold the offset to its
// source with no freedom left and nothing repeated, one dimension drives the
// distance, and moving the source moves the offset.

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "vs/sketch/offset.hpp"
#include "vs/sketch/profile.hpp"
#include "vs/sketch/solver.hpp"

using namespace vs::sketch;
using Catch::Approx;
using vs::core::ProductSettings;

namespace {

const ProductSettings kSettings = ProductSettings::defaults();
constexpr double kPi = std::numbers::pi;

// The positions that pin down a set of curves: line ends, arc ends and
// centres, circle centres and radii (as a point), sorted.
std::vector<dvec2> shape_of(const Sketch& s, const std::vector<Id>& curves) {
  std::vector<dvec2> pts;
  for (const auto& id : curves) {
    if (auto g = line_geometry(s, id)) {
      pts.push_back(g->start);
      pts.push_back(g->end);
    } else if (auto a = arc_geometry(s, id)) {
      pts.push_back(a->start());
      pts.push_back(a->end());
      pts.push_back(a->center);
    } else if (auto b = bezier_geometry(s, id)) {
      for (const auto& p : b->p) pts.push_back(p);
    } else if (auto c = circle_geometry(s, id)) {
      pts.push_back(c->center);
      pts.push_back({c->radius, 0.0});
    }
  }
  std::ranges::sort(pts, [](const dvec2& a, const dvec2& b) {
    const double ax = std::round(a.x * 1e4), bx = std::round(b.x * 1e4);
    return ax != bx ? ax < bx : a.y < b.y;
  });
  return pts;
}

void check_same(const std::vector<dvec2>& a, const std::vector<dvec2>& b, double tol = 1e-6) {
  REQUIRE(a.size() == b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    INFO("point " << i << ": (" << a[i].x << ", " << a[i].y << ") vs (" << b[i].x << ", "
                  << b[i].y << ")");
    CHECK(vs::core::distance(a[i], b[i]) <= tol);
  }
}

// Holds the source where it is, with nothing repeated: Fix on line ends and
// circles; an arc's points fixed while it has two or more freedoms left, and
// its last freedom by one coordinate (along where the point could still
// move) from a fixed point.
Sketch held(Sketch s, const std::vector<Id>& source) {
  std::vector<Id> fixed;
  const auto is_fixed = [&](const Id& p) { return std::ranges::find(fixed, p) != fixed.end(); };
  const auto fix = [&](const Id& p) {
    s.fix(p);
    fixed.push_back(p);
  };
  for (const auto& id : source) {
    const Entity& e = *s.find_entity(id);
    if (const auto* l = e.as<Line>()) {
      for (const Id& p : {l->start, l->end}) {
        if (!is_fixed(p)) fix(p);
      }
    } else if (const auto* b = e.as<Bezier>()) {
      for (const Id& p : {b->start, b->control1, b->control2, b->end}) {
        if (!is_fixed(p)) fix(p);
      }
    } else if (e.as<Circle>()) {
      s.fix(id);
    } else if (const auto* a = e.as<Arc>()) {
      const Arc arc = *a;
      const auto freedoms = [&] {
        const int known = (is_fixed(arc.center) ? 1 : 0) + (is_fixed(arc.start) ? 1 : 0) +
                          (is_fixed(arc.end) ? 1 : 0);
        return known == 0 ? 5 : known == 1 ? 3 : known == 2 ? 1 : 0;
      };
      for (const Id& p : {arc.center, arc.start, arc.end}) {
        if (is_fixed(p)) continue;
        if (freedoms() >= 2) {
          fix(p);
          continue;
        }
        if (freedoms() == 0) break;
        // One freedom: the point moves round the circle, or the centre along
        // the bisector of the ends.
        const dvec2 at = *s.point(p);
        dvec2 along{};
        if (p == arc.center) {
          const dvec2 d = *s.point(arc.end) - *s.point(arc.start);
          along = {-d.y, d.x};
        } else {
          const dvec2 r = at - *s.point(arc.center);
          along = {-r.y, r.x};
        }
        const Id& from = fixed.front();
        const dvec2 f = *s.point(from);
        if (std::abs(along.x) >= std::abs(along.y)) {
          s.add_constraint(ConstraintKind::HorizontalDistance, {from, p}, at.x - f.x);
        } else {
          s.add_constraint(ConstraintKind::VerticalDistance, {from, p}, at.y - f.y);
        }
        fixed.push_back(p);
      }
    }
  }
  return s;
}

// With the source held, the linked offset has no freedom left, repeats
// nothing, and solving doesn't move it.
void check_held(const Sketch& linked, const std::vector<Id>& source, const LinkedOffset& r) {
  {
    // The hold alone is exact.
    Sketch only = held(linked, source);
    for (const auto& id : r.constraints) only.remove_constraint(id);
    const auto report = solve(only, kSettings);
    REQUIRE(report.redundant.empty());
  }
  Sketch t = held(linked, source);
  const auto before = shape_of(t, r.offset.curves);
  const auto report = solve(t, kSettings);
  INFO("status " << to_string(report.status) << ", dof " << report.dof << ", redundant "
                 << report.redundant.size() << ", conflicting " << report.conflicting.size());
  for (const auto& id : report.redundant) UNSCOPED_INFO("redundant " << t.label(id));
  CHECK(report.status == SolveStatus::Solved);
  CHECK(report.dof == 0);
  CHECK(report.redundant.empty());
  CHECK(report.conflicting.empty());
  check_same(shape_of(t, r.offset.curves), before);
}

// A plain offset of the source as `solved` has it.
std::vector<dvec2> plain_offset(const Sketch& solved, const std::vector<Id>& source,
                                const OffsetOptions& options) {
  Sketch plain = solved;
  auto p = offset_curves(plain, source, options, kSettings);
  if (!p.ok()) UNSCOPED_INFO(p.error().code << ": " << p.error().message);
  REQUIRE(p.ok());
  return shape_of(plain, p->curves);
}

// Changing the driving dimension to `d` gives what a plain offset by `d`
// (with the same sign) gives.
void check_thickness(const Sketch& linked, const std::vector<Id>& source, const LinkedOffset& r,
                     const OffsetOptions& options, double d) {
  Sketch t = held(linked, source);
  REQUIRE(t.set_dimension(r.thickness, d));
  const auto report = solve(t, kSettings);
  REQUIRE(report.status == SolveStatus::Solved);
  OffsetOptions o = options;
  o.distance = options.distance > 0 ? d : -d;
  check_same(shape_of(t, r.offset.curves), plain_offset(t, source, o));
}

// Moving source point `point` by `by` (and holding the source there) moves
// the offset with it: what a plain offset of the moved source gives. Moves
// stay under the thickness: a point held square off its source at a
// distance has a mirror image on the other side, and a jump further than
// that can land on it, as in any constrained sketch.
void check_follows(const Sketch& linked, const std::vector<Id>& source, const LinkedOffset& r,
                   const OffsetOptions& options, const Id& point, dvec2 by) {
  Sketch t = linked;
  t.set_point(point, *t.point(point) + by);
  t = held(t, source);
  const auto report = solve(t, kSettings);
  REQUIRE(report.status == SolveStatus::Solved);
  check_same(shape_of(t, r.offset.curves), plain_offset(t, source, options));
}

std::size_t count(const Sketch& s, const LinkedOffset& r, ConstraintKind kind) {
  return static_cast<std::size_t>(std::ranges::count_if(r.constraints, [&](const Id& id) {
    return s.find_constraint(id)->kind == kind;
  }));
}

}  // namespace

TEST_CASE("Thickening a line closes it into a held rectangle", "[offset][linked]") {
  Sketch s;
  const Id p0 = s.add_point({0, 0}), p1 = s.add_point({0, 40});
  const std::vector<Id> src{s.add_line(p0, p1)};
  Sketch t = s;
  const LinkedOffsetOptions opts{.offset = {.distance = -3.0}};
  auto r = offset_curves_linked(t, src, opts, kSettings);
  REQUIRE(r.ok());
  CHECK(r->offset.curves.size() == 1);
  CHECK(r->caps.size() == 2);
  REQUIRE(!r->thickness.is_null());
  CHECK(t.find_constraint(r->thickness)->dimension->value == 3.0);
  // Its own end caps: both square, one driving, one Equal; both ends pinned,
  // so no Parallel.
  CHECK(count(t, *r, ConstraintKind::Perpendicular) == 2);
  CHECK(count(t, *r, ConstraintKind::Equal) == 1);
  CHECK(count(t, *r, ConstraintKind::Parallel) == 0);
  // The wall is one closed profile.
  auto profiles = extract_profiles(t, kSettings);
  REQUIRE(profiles.ok());
  REQUIRE(profiles->size() == 1);
  CHECK((*profiles)[0].area() == Approx(120.0));

  check_held(t, src, *r);
  check_thickness(t, src, *r, opts.offset, 5.0);
  check_follows(t, src, *r, opts.offset, p1, {0.5, 1.0});
}

TEST_CASE("Thickening an open L with sharp and round corners", "[offset][linked]") {
  Sketch s;
  const Id p0 = s.add_point({0, 0}), p1 = s.add_point({10, 0}), p2 = s.add_point({10, 10});
  const std::vector<Id> src{s.add_line(p0, p1), s.add_line(p1, p2)};
  for (const double d : {1.0, -1.0}) {
    for (const auto corners : {OffsetCorners::Extend, OffsetCorners::Round}) {
      INFO("distance " << d << (corners == OffsetCorners::Round ? ", round" : ", extend"));
      Sketch t = s;
      const LinkedOffsetOptions opts{.offset = {.distance = d, .corners = corners}};
      auto r = offset_curves_linked(t, src, opts, kSettings);
      REQUIRE(r.ok());
      CHECK(r->caps.size() == 2);
      auto profiles = extract_profiles(t, kSettings);
      REQUIRE(profiles.ok());
      CHECK(profiles->size() == 1);
      check_held(t, src, *r);
      check_thickness(t, src, *r, opts.offset, 2.0);
      check_follows(t, src, *r, opts.offset, p2, {0.4, 0.6});
    }
  }
}

TEST_CASE("Thickening a line and a tangent arc, the usual revolve profile", "[offset][linked]") {
  // Up the y axis to (20, 30), then a quarter turn clockwise about (30, 30)
  // to (30, 40): smooth at the joint.
  Sketch s;
  const Id a = s.add_point({20, 0}), b = s.add_point({20, 30});
  const Id c = s.add_point({30, 30}), e = s.add_point({30, 40});
  const Id line = s.add_line(a, b);
  const Id arc = s.add_arc(c, e, b);  // counter-clockwise e → b; the chain runs b → e
  const std::vector<Id> src{line, arc};
  for (const double d : {2.0, -2.0}) {
    INFO("distance " << d);
    Sketch t = s;
    const LinkedOffsetOptions opts{.offset = {.distance = d}};
    auto r = offset_curves_linked(t, src, opts, kSettings);
    REQUIRE(r.ok());
    CHECK(r->offset.curves.size() == 2);
    // Every joint pinned: the line needs no Parallel.
    CHECK(count(t, *r, ConstraintKind::Parallel) == 0);
    auto profiles = extract_profiles(t, kSettings);
    REQUIRE(profiles.ok());
    CHECK(profiles->size() == 1);
    check_held(t, src, *r);
    check_thickness(t, src, *r, opts.offset, 1.5);
    check_follows(t, src, *r, opts.offset, a, {0.0, -3.0});
  }
}

TEST_CASE("Thickening an S of two arcs", "[offset][linked]") {
  // Counter-clockwise round (0, 0) from (10, 0) to (0, 10), then clockwise
  // round (0, 20) to (-10, 20): smooth, turning both ways.
  Sketch s;
  const Id c0 = s.add_point({0, 0}), c1 = s.add_point({0, 20});
  const Id p0 = s.add_point({10, 0}), p1 = s.add_point({0, 10}), p2 = s.add_point({-10, 20});
  const Id a0 = s.add_arc(c0, p0, p1);
  const Id a1 = s.add_arc(c1, p2, p1);
  const std::vector<Id> src{a0, a1};
  for (const double d : {1.0, -1.0}) {
    INFO("distance " << d);
    Sketch t = s;
    const LinkedOffsetOptions opts{.offset = {.distance = d}};
    auto r = offset_curves_linked(t, src, opts, kSettings);
    REQUIRE(r.ok());
    check_held(t, src, *r);
    check_thickness(t, src, *r, opts.offset, 2.5);
    check_follows(t, src, *r, opts.offset, p2, {-0.3, 0.4});
  }
}

TEST_CASE("Thickening a U: a line with two sharp corners gets its own distance", "[offset][linked]") {
  Sketch s;
  const Id p0 = s.add_point({0, 20}), p1 = s.add_point({0, 0}), p2 = s.add_point({30, 0}),
           p3 = s.add_point({30, 20});
  const std::vector<Id> src{s.add_line(p0, p1), s.add_line(p1, p2), s.add_line(p2, p3)};
  for (const double d : {2.0, -2.0}) {
    INFO("distance " << d);
    Sketch t = s;
    const LinkedOffsetOptions opts{.offset = {.distance = d}};
    auto r = offset_curves_linked(t, src, opts, kSettings);
    REQUIRE(r.ok());
    CHECK(count(t, *r, ConstraintKind::Parallel) == 3);
    CHECK(count(t, *r, ConstraintKind::PointOnCurve) == 1);  // the middle line's foot
    check_held(t, src, *r);
    check_thickness(t, src, *r, opts.offset, 4.0);
    check_follows(t, src, *r, opts.offset, p2, {1.0, 0.5});
  }
}

TEST_CASE("An arc between two sharp corners gets its own radius", "[offset][linked]") {
  // A line, an arc bulging up, a line: sharp at both joints.
  Sketch s;
  const Id p0 = s.add_point({-20, 10}), p1 = s.add_point({-10, 0}), p2 = s.add_point({10, 0}),
           p3 = s.add_point({20, 10});
  const Id centre = s.add_point({0, -10});
  const Id arc = s.add_arc(centre, p2, p1);  // counter-clockwise p2 → p1 over the top
  const std::vector<Id> src{s.add_line(p0, p1), arc, s.add_line(p2, p3)};
  for (const double d : {1.0, -1.0}) {
    INFO("distance " << d);
    Sketch t = s;
    const LinkedOffsetOptions opts{.offset = {.distance = d}};
    auto r = offset_curves_linked(t, src, opts, kSettings);
    REQUIRE(r.ok());
    check_held(t, src, *r);
    check_thickness(t, src, *r, opts.offset, 1.5);
    check_follows(t, src, *r, opts.offset, p0, {-0.5, 0.5});
  }
}

TEST_CASE("Linked offsets of closed loops add no caps", "[offset][linked]") {
  SECTION("a rectangle, both ways and both corners") {
    Sketch s;
    const Id a = s.add_point({0, 0}), b = s.add_point({30, 0}), c = s.add_point({30, 20}),
             d = s.add_point({0, 20});
    const std::vector<Id> src{s.add_line(a, b), s.add_line(b, c), s.add_line(c, d),
                              s.add_line(d, a)};
    for (const double dist : {2.0, -2.0}) {
      for (const auto corners : {OffsetCorners::Extend, OffsetCorners::Round}) {
        Sketch t = s;
        const LinkedOffsetOptions opts{.offset = {.distance = dist, .corners = corners}};
        auto r = offset_curves_linked(t, src, opts, kSettings);
        REQUIRE(r.ok());
        CHECK(r->caps.empty());
        check_held(t, src, *r);
        check_thickness(t, src, *r, opts.offset, 3.0);
        check_follows(t, src, *r, opts.offset, c, {1.0, 0.5});
      }
    }
  }
  SECTION("a slot") {
    Sketch s;
    const Id a = s.add_point({0, 0}), b = s.add_point({30, 0}), c = s.add_point({30, 10}),
             d = s.add_point({0, 10});
    const Id cr = s.add_point({30, 5}), cl = s.add_point({0, 5});
    const std::vector<Id> src{s.add_line(a, b), s.add_arc(cr, b, c), s.add_line(c, d),
                              s.add_arc(cl, d, a)};
    for (const double dist : {2.0, -2.0}) {
      Sketch t = s;
      const LinkedOffsetOptions opts{.offset = {.distance = dist}};
      auto r = offset_curves_linked(t, src, opts, kSettings);
      REQUIRE(r.ok());
      check_held(t, src, *r);
      check_thickness(t, src, *r, opts.offset, 1.0);
    }
  }
  SECTION("a circle") {
    Sketch s;
    const std::vector<Id> src{s.add_circle(dvec2{5, 5}, 10.0)};
    for (const double dist : {2.0, -2.0}) {
      Sketch t = s;
      const LinkedOffsetOptions opts{.offset = {.distance = dist}};
      auto r = offset_curves_linked(t, src, opts, kSettings);
      REQUIRE(r.ok());
      check_held(t, src, *r);
      check_thickness(t, src, *r, opts.offset, 3.0);
    }
  }
}

TEST_CASE("Linked offsets: open ends as construction, and an expression", "[offset][linked]") {
  Sketch s;
  const std::vector<Id> src{s.add_line(dvec2{0, 0}, dvec2{10, 0})};
  Sketch t = s;
  auto r = offset_curves_linked(
      t, src, {.offset = {.distance = 1.0}, .close_ends = false, .expression = "wall"}, kSettings);
  REQUIRE(r.ok());
  CHECK(r->caps.empty());
  CHECK(t.find_constraint(r->thickness)->dimension->expression == "wall");
  for (const auto& id : r->construction) CHECK(t.find_entity(id)->construction);
  check_held(t, src, *r);
}

TEST_CASE("Thickening Beziers holds their control polygons", "[offset][linked]") {
  constexpr OffsetBeziers kPoly = OffsetBeziers::ControlPolygon;
  SECTION("a gentle curve, all three ways the inner points can go") {
    struct Case {
      const char* name;
      dvec2 p[4];
    };
    const Case cases[] = {
        // The polygon turns at both inner points: they meet the middle leg.
        {"both meet", {{0, 0}, {0, 20}, {15, 35}, {35, 40}}},
        // Straight on at the start: the first inner point moves with its handle.
        {"start moves", {{0, 0}, {0, 15}, {0, 30}, {20, 40}}},
        // Straight on at the end.
        {"end moves", {{0, 0}, {10, 20}, {25, 40}, {40, 60}}},
        // Straight on at both.
        {"both move", {{0, 0}, {0, 10}, {0, 20}, {0, 30}}},
    };
    for (const auto& c : cases) {
      for (const double d : {1.5, -1.5}) {
        INFO(c.name << ", distance " << d);
        Sketch s;
        const Id p0 = s.add_point(c.p[0]), p1 = s.add_point(c.p[1]), p2 = s.add_point(c.p[2]),
                 p3 = s.add_point(c.p[3]);
        const std::vector<Id> src{s.add_bezier(p0, p1, p2, p3)};
        Sketch t = s;
        const LinkedOffsetOptions opts{.offset = {.distance = d, .beziers = kPoly}};
        auto r = offset_curves_linked(t, src, opts, kSettings);
        REQUIRE(r.ok());
        REQUIRE(r->offset.curves.size() == 1);  // one Bezier, not a fit
        CHECK(r->caps.size() == 2);
        CHECK(r->bezier_deviation < 0.2);
        auto profiles = extract_profiles(t, kSettings);
        REQUIRE(profiles.ok());
        CHECK(profiles->size() == 1);
        check_held(t, src, *r);
        check_thickness(t, src, *r, opts.offset, 1.0);
        check_follows(t, src, *r, opts.offset, p2, {0.3, -0.2});
        check_follows(t, src, *r, opts.offset, p3, {0.5, 0.4});
      }
    }
  }
  SECTION("a line running smoothly into a Bezier, and a sharp corner rounded") {
    Sketch s;
    const Id a = s.add_point({20, 0}), b = s.add_point({20, 20});
    const Id c1 = s.add_point({20, 30}), c2 = s.add_point({25, 40}), e = s.add_point({40, 45});
    const Id f = s.add_point({60, 30});
    const std::vector<Id> src{s.add_line(a, b), s.add_bezier(b, c1, c2, e), s.add_line(e, f)};
    for (const double d : {2.0, -2.0}) {
      INFO("distance " << d);
      Sketch t = s;
      const LinkedOffsetOptions opts{.offset = {.distance = d, .beziers = kPoly}};
      auto r = offset_curves_linked(t, src, opts, kSettings);
      if (!r.ok()) {
        // Insetting into the sharp corner trims the Bezier's offset.
        CHECK(r.error().code == "sketch.offset.not_linkable");
        CHECK(d < 0);
        continue;
      }
      check_held(t, src, *r);
      check_thickness(t, src, *r, opts.offset, 1.0);
      check_follows(t, src, *r, opts.offset, c2, {0.4, 0.3});
    }
  }
  SECTION("a closed loop of Beziers") {
    // A rounded diamond: four Beziers meeting smoothly.
    Sketch s;
    const Id e0 = s.add_point({20, 0}), e1 = s.add_point({0, 20}), e2 = s.add_point({-20, 0}),
             e3 = s.add_point({0, -20});
    const std::vector<Id> src{
        s.add_bezier(e0, s.add_point({20, 11}), s.add_point({11, 20}), e1),
        s.add_bezier(e1, s.add_point({-11, 20}), s.add_point({-20, 11}), e2),
        s.add_bezier(e2, s.add_point({-20, -11}), s.add_point({-11, -20}), e3),
        s.add_bezier(e3, s.add_point({11, -20}), s.add_point({20, -11}), e0)};
    for (const double d : {2.0, -2.0}) {
      Sketch t = s;
      const LinkedOffsetOptions opts{.offset = {.distance = d, .beziers = kPoly}};
      auto r = offset_curves_linked(t, src, opts, kSettings);
      REQUIRE(r.ok());
      CHECK(r->caps.empty());
      CHECK(r->offset.curves.size() == 4);
      check_held(t, src, *r);
      check_thickness(t, src, *r, opts.offset, 1.0);
    }
  }
}

TEST_CASE("Linked offsets refuse handles of no length and what a plain offset refuses",
          "[offset][linked]") {
  Sketch s;
  const Id line = s.add_line(dvec2{0, 0}, dvec2{10, 0});
  const Id bz = s.add_bezier(dvec2{10, 0}, dvec2{10, 0}, dvec2{20, 5}, dvec2{20, 10});
  const Sketch before = s;
  const std::vector<Id> both{line, bz};
  auto r = offset_curves_linked(s, both, {.offset = {.distance = 1.0}}, kSettings);
  REQUIRE(!r.ok());
  CHECK(r.error().code == "sketch.offset.not_linkable");
  CHECK(r.error().subjects[0].id == bz);
  CHECK(s == before);

  const std::vector<Id> one{line};
  auto tiny = offset_curves_linked(s, one, {.offset = {.distance = 1e-9}}, kSettings);
  REQUIRE(!tiny.ok());
  CHECK(tiny.error().code == "sketch.offset.distance");
  CHECK(s == before);
}

TEST_CASE("A thickened dome section is one profile", "[offset][linked]") {
  // A quarter circle of radius 30 about the origin, from (30, 0) to (0, 30):
  // a dome's section, thickened inward by 2.
  Sketch s;
  const Id o = s.add_point({0, 0});
  const Id arc = s.add_arc(o, s.add_point({30, 0}), s.add_point({0, 30}));
  const std::vector<Id> src{arc};
  Sketch t = s;
  auto r = offset_curves_linked(t, src, {.offset = {.distance = 2.0}}, kSettings);
  REQUIRE(r.ok());
  // The chain runs counter-clockwise, so its left is the centre: inward.
  const auto g = arc_geometry(t, r->offset.curves[0]);
  CHECK(g->radius == Approx(28.0));
  auto profiles = extract_profiles(t, kSettings);
  REQUIRE(profiles.ok());
  REQUIRE(profiles->size() == 1);
  CHECK((*profiles)[0].area() == Approx(kPi / 4 * (30.0 * 30.0 - 28.0 * 28.0)).epsilon(1e-3));
  check_held(t, src, *r);
}
