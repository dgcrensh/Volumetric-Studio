// Linked offsets (decision 0044): offset_curves() plus the constraints that
// hold the offset to its source.
//
// Counting freedoms. A sketch point has two; an arc's end points have one
// fewer between them (the end stays on the start's radius). An offset point
// is either
//   pinned: square off a source point at the offset distance (open ends,
//     smooth joints, a corner arc's ends), held by a line from the source
//     point with two constraints (square to the source, and its length), or
//   met: a sharp corner where two neighbouring offsets cross, fixed by the
//     two curves it lies on.
// A line needs a direction and a distance: two pinned ends give both, one
// gives the distance (add Parallel), none gives neither (add Parallel and a
// construction line from the source's start to a point on the offset). An
// arc's centre is its source's, so it needs only its radius: one pinned end
// gives it, none needs the construction line. An arc with both ends pinned
// would fix its radius twice, so its forward end (in travel order) keeps
// only its square-to-the-source constraint; each joint is the forward end of
// at most one curve, so no point loses two. That leaves the offset with no
// freedom and nothing repeated once the source is held, which the tests
// check through the solver.

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <vector>

#include <fmt/format.h>

#include "vs/sketch/offset.hpp"

#include "bezier_polygon.hpp"

namespace vs::sketch {

namespace {

Diagnostic error(const Sketch& sketch, std::string code, std::string message, const Id& subject) {
  return Diagnostic::error(std::move(code), std::move(message),
                           {sketch.subject(subject), sketch.sketch_subject()});
}

struct SourceEnds {
  Id start;
  Id end;
};

// A source curve's end points in travel order.
SourceEnds travel_ends(const Sketch& sketch, const OffsetChain& chain, const Id& curve) {
  SourceEnds e;
  const Entity& ent = *sketch.find_entity(curve);
  if (const auto* l = ent.as<Line>()) e = {l->start, l->end};
  if (const auto* a = ent.as<Arc>()) e = {a->start, a->end};
  if (const auto* b = ent.as<Bezier>()) e = {b->start, b->end};
  for (std::size_t i = 0; i < chain.curves.size(); ++i) {
    if (chain.curves[i] == curve && chain.reversed[i]) std::swap(e.start, e.end);
  }
  return e;
}

// The centre point of an arc or circle; null for a line.
Id centre_of(const Sketch& sketch, const Id& curve) {
  const Entity& ent = *sketch.find_entity(curve);
  if (const auto* a = ent.as<Arc>()) return a->center;
  if (const auto* c = ent.as<Circle>()) return c->center;
  return {};
}

// A Bézier's four control points in travel order.
std::array<Id, 4> travel_controls(const Sketch& sketch, const OffsetChain& chain, const Id& curve) {
  const Bezier& b = *sketch.find_entity(curve)->as<Bezier>();
  std::array<Id, 4> p{b.start, b.control1, b.control2, b.end};
  if (travel_ends(sketch, chain, curve).start != b.start) std::reverse(p.begin(), p.end());
  return p;
}

// Lines first, then arcs, then Béziers: the plainer constraint wins.
int rank(const Sketch& sketch, const Id& curve) {
  switch (sketch.find_entity(curve)->kind()) {
    case EntityKind::Line: return 0;
    case EntityKind::Bezier: return 2;
    default: return 1;
  }
}

// What holds a pinned offset point: the source point it sits square off, and
// the source curve it is square to.
struct Pin {
  Id point;
  Id curve;
};

class Linker {
 public:
  Linker(Sketch& sketch, const LinkedOffsetOptions& options, const core::ProductSettings& settings,
         LinkedOffset& out)
      : s_(sketch),
        options_(options),
        d_(std::abs(options.offset.distance)),
        tol_(settings.linear_tolerance_mm),
        min_feature_(settings.min_feature_size_mm()),
        out_(out) {}

  // nullopt, or why the path can't be held.
  std::optional<Diagnostic> link(const OffsetPath& path) {
    if (path.pieces.size() == 1 && path.pieces[0].start.is_null()) {
      link_circle(path.pieces[0]);
      return std::nullopt;
    }
    const auto& pieces = path.pieces;
    const std::size_t n = pieces.size();
    const bool closed = path.source.closed;
    const std::size_t joints = closed ? n : n + 1;

    // Joint k is the start of piece k; joint n (open) is the last one's end.
    std::vector<Id> q(joints);
    for (std::size_t k = 0; k < n; ++k) q[k] = pieces[k].start;
    if (!closed) q[n] = pieces[n - 1].end;

    std::vector<std::optional<Pin>> pin(joints);
    for (std::size_t k = 0; k < joints; ++k) {
      std::vector<Pin> candidates;
      if (k < n && !pieces[k].corner) {
        candidates.push_back({travel_ends(s_, path.source, pieces[k].source).start, pieces[k].source});
      }
      if (k > 0 || closed) {
        const OffsetPiece& before = pieces[(k + n - 1) % n];
        if (!before.corner) {
          candidates.push_back({travel_ends(s_, path.source, before.source).end, before.source});
        }
      }
      // A line's square is the plainer constraint: try lines first.
      std::stable_sort(candidates.begin(), candidates.end(), [&](const Pin& a, const Pin& b) {
        return rank(s_, a.curve) < rank(s_, b.curve);
      });
      for (const Pin& c : candidates) {
        if (square_off(*s_.point(c.point), *s_.point(q[k]), c.curve)) {
          pin[k] = c;
          break;
        }
      }
    }

    // A Bézier's offset is held through its ends: both must sit square off
    // the source's (a trim at an inside corner moves them).
    for (std::size_t k = 0; k < n; ++k) {
      if (s_.find_entity(pieces[k].curve)->kind() == EntityKind::Bezier &&
          (!pin[k] || !pin[(k + 1) % joints])) {
        return error(s_, "sketch.offset.not_linkable",
                     fmt::format("The offset of {} is trimmed at an inside corner, which constraints "
                                 "can't hold: round the corner off in the source, or use Offset",
                                 s_.label(pieces[k].source)),
                     pieces[k].source);
      }
    }

    // An arc pinned at both ends keeps its forward end's length out.
    std::vector<bool> keep_length(joints, true);
    for (std::size_t k = 0; k < n; ++k) {
      const std::size_t e = (k + 1) % joints;
      if (s_.find_entity(pieces[k].curve)->kind() == EntityKind::Arc && pin[k] && pin[e]) {
        keep_length[e] = false;
      }
    }

    for (std::size_t k = 0; k < joints; ++k) {
      if (!pin[k]) continue;
      const bool cap = !closed && (k == 0 || k == n);
      const Id rib = s_.add_line(pin[k]->point, q[k], !(cap && options_.close_ends));
      if (cap && options_.close_ends) {
        out_.caps.push_back(rib);
      } else {
        out_.construction.push_back(rib);
      }
      square(rib, pin[k]->curve, pin[k]->point);
      if (keep_length[k]) length(rib);
    }

    for (std::size_t k = 0; k < n; ++k) {
      const OffsetPiece& pc = pieces[k];
      const int pinned = (pin[k] ? 1 : 0) + (pin[(k + 1) % joints] ? 1 : 0);
      const EntityKind kind = s_.find_entity(pc.curve)->kind();
      if (kind == EntityKind::Bezier) {
        link_bezier(pc, path.source);
      } else if (kind == EntityKind::Line) {
        if (pinned < 2) add(ConstraintKind::Parallel, {pc.source, pc.curve});
        if (pinned == 0) foot(pc, path.source);
      } else if (pinned == 0) {
        if (pc.corner) {
          // Never expected: a corner arc's ends sit square off its centre.
          const Id rib = s_.add_line(pc.source, pc.start, true);
          out_.construction.push_back(rib);
          length(rib);
        } else {
          foot(pc, path.source);
        }
      }
    }
    return std::nullopt;
  }

 private:
  // Whether q sits square off source point p on `curve`, at the distance.
  [[nodiscard]] bool square_off(const dvec2& p, const dvec2& q, const Id& curve) const {
    const dvec2 v = q - p;
    if (std::abs(core::length(v) - d_) > tol_) return false;
    if (const auto line = line_geometry(s_, curve)) {
      return std::abs(core::dot(v, core::normalize(line->end - line->start))) <= tol_;
    }
    if (const auto* b = s_.find_entity(curve)->as<Bezier>()) {
      const Id& next = sketch_point_at(*b, p) == b->start ? b->control1 : b->control2;
      return std::abs(core::dot(v, core::normalize(*s_.point(next) - p))) <= tol_;
    }
    const dvec2 c = *s_.point(centre_of(s_, curve));
    return std::abs(core::cross(v, core::normalize(p - c))) <= tol_;
  }

  Id add(ConstraintKind kind, std::vector<Id> refs, std::optional<double> value = std::nullopt) {
    const Id id = s_.add_constraint(kind, std::move(refs), value);
    out_.constraints.push_back(id);
    return id;
  }

  // The Bézier end (start or end point id) at position p.
  [[nodiscard]] Id sketch_point_at(const Bezier& b, const dvec2& p) const {
    return core::distance(*s_.point(b.start), p) <= core::distance(*s_.point(b.end), p) ? b.start
                                                                                          : b.end;
  }

  // A construction line along a Bézier's handle at its end point `end`
  // (shared by everything that needs it).
  Id handle_line(const Id& bezier, const Id& end) {
    const auto key = std::make_pair(bezier, end);
    if (auto it = handles_.find(key); it != handles_.end()) return it->second;
    const Bezier& b = *s_.find_entity(bezier)->as<Bezier>();
    const Id id = s_.add_line(end, end == b.start ? b.control1 : b.control2, true);
    out_.construction.push_back(id);
    handles_[key] = id;
    return id;
  }

  Id construction_line(const Id& a, const Id& b) {
    const Id id = s_.add_line(a, b, true);
    out_.construction.push_back(id);
    return id;
  }

  // Holds `rib`, which starts at source point `at`, square to a source curve.
  void square(const Id& rib, const Id& curve, const Id& at) {
    if (s_.find_entity(curve)->kind() == EntityKind::Bezier) {
      add(ConstraintKind::Perpendicular, {rib, handle_line(curve, at)});
      return;
    }
    const Id c = centre_of(s_, curve);
    if (c.is_null()) {
      add(ConstraintKind::Perpendicular, {rib, curve});
    } else {
      add(ConstraintKind::PointOnCurve, {c, rib});
    }
  }

  // The first length drives; the rest are Equal to it.
  void length(const Id& rib) {
    if (out_.thickness.is_null()) {
      out_.thickness = add(ConstraintKind::Distance, {rib}, d_);
      s_.find_constraint(out_.thickness)->dimension->expression = options_.expression;
    } else {
      add(ConstraintKind::Equal, {rib, driver_});
    }
    if (driver_.is_null()) driver_ = rib;
  }

  Id construction_point(const dvec2& at) {
    const Id id = s_.add_point(at, true);
    out_.construction.push_back(id);
    return id;
  }

  // A construction line from the source's start, square to it, to a point on
  // the offset curve.
  void foot(const OffsetPiece& pc, const OffsetChain& chain) {
    const Id p = travel_ends(s_, chain, pc.source).start;
    const dvec2 pp = *s_.point(p);
    dvec2 at{};
    if (const auto line = line_geometry(s_, pc.curve)) {
      const dvec2 u = core::normalize(line->end - line->start);
      at = line->start + u * core::dot(pp - line->start, u);
    } else {
      const auto arc = arc_geometry(s_, pc.curve);
      at = arc->center + core::normalize(pp - arc->center) * arc->radius;
    }
    const Id f = construction_point(at);
    const Id rib = s_.add_line(p, f, true);
    out_.construction.push_back(rib);
    add(ConstraintKind::PointOnCurve, {f, pc.curve});
    square(rib, pc.source, p);
    length(rib);
  }

  // A Bézier's offset follows its source's control polygon (bezier_polygon.hpp):
  // its ends are pinned already; each handle stays parallel to the source's,
  // or its inner point moves with the source's; the middle leg stays
  // parallel to the source's, at the distance when both inner points meet it.
  void link_bezier(const OffsetPiece& pc, const OffsetChain& chain) {
    const auto p = travel_controls(s_, chain, pc.source);
    const Bezier& ob = *s_.find_entity(pc.curve)->as<Bezier>();
    const std::array<Id, 4> q{ob.start, ob.control1, ob.control2, ob.end};
    BezierGeometry g;
    for (int i = 0; i < 4; ++i) g.p[i] = *s_.point(p[static_cast<std::size_t>(i)]);
    const auto modes = detail::polygon_modes(g, min_feature_);
    const Id l0 = handle_line(pc.source, p[0]);
    const Id l2 = handle_line(pc.source, p[3]);
    if (modes->start_meets) {
      add(ConstraintKind::Parallel, {l0, construction_line(q[0], q[1])});
    } else {
      const Id rib = construction_line(p[1], q[1]);
      add(ConstraintKind::Perpendicular, {rib, l0});
      length(rib);
    }
    if (modes->end_meets) {
      add(ConstraintKind::Parallel, {l2, construction_line(q[3], q[2])});
    } else {
      const Id rib = construction_line(p[2], q[2]);
      add(ConstraintKind::Perpendicular, {rib, l2});
      length(rib);
    }
    if (modes->start_meets || modes->end_meets) {
      const Id l1 = construction_line(p[1], p[2]);
      const Id m1 = construction_line(q[1], q[2]);
      add(ConstraintKind::Parallel, {l1, m1});
      if (modes->start_meets && modes->end_meets) {
        const dvec2 a = *s_.point(q[1]);
        const dvec2 u = core::normalize(*s_.point(q[2]) - a);
        const Id f = construction_point(a + u * core::dot(g.p[1] - a, u));
        const Id rib = construction_line(p[1], f);
        add(ConstraintKind::PointOnCurve, {f, m1});
        add(ConstraintKind::Perpendicular, {rib, l1});
        length(rib);
      }
    }
    out_.bezier_deviation = std::max(out_.bezier_deviation, deviation(g, pc.curve));
  }

  // How far a Bézier offset strays from the true offset of `source`: the
  // largest difference between d and its points' distance to the source.
  [[nodiscard]] double deviation(const BezierGeometry& source, const Id& offset) const {
    const BezierGeometry o = *bezier_geometry(s_, offset);
    constexpr int kSamples = 64, kSource = 512;
    double worst = 0.0;
    for (int i = 0; i <= kSamples; ++i) {
      const dvec2 x = o.at(static_cast<double>(i) / kSamples);
      double best_t = 0.0, best = core::distance(x, source.at(0.0));
      for (int j = 1; j <= kSource; ++j) {
        const double t = static_cast<double>(j) / kSource;
        const double dj = core::distance(x, source.at(t));
        if (dj < best) {
          best = dj;
          best_t = t;
        }
      }
      double lo = std::max(0.0, best_t - 1.0 / kSource), hi = std::min(1.0, best_t + 1.0 / kSource);
      for (int it = 0; it < 60; ++it) {
        const double m1 = lo + (hi - lo) * 0.381966, m2 = hi - (hi - lo) * 0.381966;
        if (core::distance(x, source.at(m1)) < core::distance(x, source.at(m2))) {
          hi = m2;
        } else {
          lo = m1;
        }
      }
      best = std::min(best, core::distance(x, source.at(0.5 * (lo + hi))));
      worst = std::max(worst, std::abs(best - d_));
    }
    return worst;
  }

  // A circle: a horizontal construction line through the centre from the
  // source circle to the offset.
  void link_circle(const OffsetPiece& pc) {
    const auto src = circle_geometry(s_, pc.source);
    const auto off = circle_geometry(s_, pc.curve);
    const Id a = construction_point(src->center + dvec2{src->radius, 0.0});
    const Id b = construction_point(off->center + dvec2{off->radius, 0.0});
    const Id rib = s_.add_line(a, b, true);
    out_.construction.push_back(rib);
    add(ConstraintKind::PointOnCurve, {a, pc.source});
    add(ConstraintKind::PointOnCurve, {b, pc.curve});
    add(ConstraintKind::Horizontal, {rib});
    square(rib, pc.source, a);
    length(rib);
  }

  Sketch& s_;
  const LinkedOffsetOptions& options_;
  double d_;
  double tol_;
  double min_feature_;
  std::map<std::pair<Id, Id>, Id> handles_;
  LinkedOffset& out_;
  Id driver_;  // the line carrying the driving dimension
};

}  // namespace

Result<LinkedOffset> offset_curves_linked(Sketch& sketch, std::span<const Id> curves,
                                          const LinkedOffsetOptions& options,
                                          const core::ProductSettings& settings) {
  for (const Id& id : curves) {
    const auto g = bezier_geometry(sketch, id);
    if (g && !detail::polygon_modes(*g, settings.min_feature_size_mm())) {
      return error(sketch, "sketch.offset.not_linkable",
                   fmt::format("{} has a handle of no length, so its offset has no direction to "
                               "hold there: pull the handle out, or use Offset",
                               sketch.label(id)),
                   id);
    }
  }
  LinkedOffsetOptions o = options;
  o.offset.beziers = OffsetBeziers::ControlPolygon;
  Sketch work = sketch;
  auto offset = offset_curves(work, curves, o.offset, settings);
  if (!offset.ok()) return offset.error();

  LinkedOffset out;
  out.offset = std::move(offset.value());
  Linker linker(work, o, settings, out);
  for (const auto& path : out.offset.paths) {
    if (auto d = linker.link(path)) return *d;
  }
  sketch = std::move(work);
  return out;
}

}  // namespace vs::sketch
