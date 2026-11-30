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

#include <cmath>
#include <optional>
#include <vector>

#include <fmt/format.h>

#include "vs/sketch/offset.hpp"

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
        out_(out) {}

  void link(const OffsetPath& path) {
    if (path.pieces.size() == 1 && path.pieces[0].start.is_null()) {
      link_circle(path.pieces[0]);
      return;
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
        return centre_of(s_, a.curve).is_null() && !centre_of(s_, b.curve).is_null();
      });
      for (const Pin& c : candidates) {
        if (square_off(*s_.point(c.point), *s_.point(q[k]), c.curve)) {
          pin[k] = c;
          break;
        }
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
      square(rib, pin[k]->curve);
      if (keep_length[k]) length(rib);
    }

    for (std::size_t k = 0; k < n; ++k) {
      const OffsetPiece& pc = pieces[k];
      const int pinned = (pin[k] ? 1 : 0) + (pin[(k + 1) % joints] ? 1 : 0);
      const EntityKind kind = s_.find_entity(pc.curve)->kind();
      if (kind == EntityKind::Line) {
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
  }

 private:
  // Whether q sits square off source point p on `curve`, at the distance.
  [[nodiscard]] bool square_off(const dvec2& p, const dvec2& q, const Id& curve) const {
    const dvec2 v = q - p;
    if (std::abs(core::length(v) - d_) > tol_) return false;
    if (const auto line = line_geometry(s_, curve)) {
      return std::abs(core::dot(v, core::normalize(line->end - line->start))) <= tol_;
    }
    const dvec2 c = *s_.point(centre_of(s_, curve));
    return std::abs(core::cross(v, core::normalize(p - c))) <= tol_;
  }

  Id add(ConstraintKind kind, std::vector<Id> refs, std::optional<double> value = std::nullopt) {
    const Id id = s_.add_constraint(kind, std::move(refs), value);
    out_.constraints.push_back(id);
    return id;
  }

  // Holds `rib` square to a source curve.
  void square(const Id& rib, const Id& curve) {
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
    square(rib, pc.source);
    length(rib);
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
    square(rib, pc.source);
    length(rib);
  }

  Sketch& s_;
  const LinkedOffsetOptions& options_;
  double d_;
  double tol_;
  LinkedOffset& out_;
  Id driver_;  // the line carrying the driving dimension
};

}  // namespace

Result<LinkedOffset> offset_curves_linked(Sketch& sketch, std::span<const Id> curves,
                                          const LinkedOffsetOptions& options,
                                          const core::ProductSettings& settings) {
  for (const Id& id : curves) {
    const Entity* e = sketch.find_entity(id);
    if (e && e->kind() == EntityKind::Bezier) {
      return error(sketch, "sketch.offset.not_linkable",
                   fmt::format("{} is a Bézier: its offset is a fit that constraints can't hold. "
                               "Use the plain Offset for it",
                               sketch.label(id)),
                   id);
    }
  }
  Sketch work = sketch;
  auto offset = offset_curves(work, curves, options.offset, settings);
  if (!offset.ok()) return offset.error();

  LinkedOffset out;
  out.offset = std::move(offset.value());
  Linker linker(work, options, settings, out);
  for (const auto& path : out.offset.paths) linker.link(path);
  sketch = std::move(work);
  return out;
}

}  // namespace vs::sketch
