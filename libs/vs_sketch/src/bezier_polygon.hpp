#pragma once

// The offset of a Bézier's control polygon (decision 0044): one Bézier
// whose legs are the source's legs moved sideways, which constraints can
// hold, where offset_curves() otherwise fits the true offset.
//
// The ends move square off the source's ends along each handle's normal.
// An inner control point is where its handle's offset meets the middle
// leg's offset when the two legs turn by at least kPolygonMinTurn (Tiller
// and Hanson's construction); otherwise, or when the middle leg is shorter
// than the minimum feature size, it moves with its handle (the handle's
// offset keeps the handle's length). When only one inner point meets, the
// middle leg runs through the other, moved one.

#include <optional>

#include "vs/sketch/sketch.hpp"

namespace vs::sketch::detail {

// sin of 10 degrees.
inline constexpr double kPolygonMinTurn = 0.17364817766693033;

struct PolygonModes {
  bool start_meets = false;
  bool end_meets = false;
};

// Which inner points meet the middle leg. nullopt when a handle is shorter
// than `min_feature`.
std::optional<PolygonModes> polygon_modes(const BezierGeometry& b, double min_feature);

// The control polygon offset `left` to the left of travel (start to end).
// nullopt when a handle is too short or the offset turns a handle round.
std::optional<BezierGeometry> polygon_offset(const BezierGeometry& b, double left,
                                             double min_feature);

}  // namespace vs::sketch::detail
