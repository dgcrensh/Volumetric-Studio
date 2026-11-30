#pragma once

// Offsetting sketch curves (decision 0041): new curves a constant distance
// to one side of a chain of lines, arcs and Béziers, or round a circle.
//
// The curves given are ordered into chains through the end points they
// share (or join by Coincident). A chain is open (two loose ends) or closed
// (a loop); a point where three or more of the given curves meet is
// refused (`sketch.offset.branching`). A circle is a closed chain of its
// own.
//
// Side: a positive distance offsets a closed chain outward (away from the
// area it encloses) and an open chain to the left of its direction of
// travel; a negative distance offsets the other way, so an inset is a
// negative distance. `offset_chains()` gives each chain's direction.
//
// Accuracy: lines, arcs and circles offset exactly. An offset arc shares
// its source's centre point, and so stays concentric when the source moves.
// The offset of a Bézier isn't a Bézier: it becomes as many cubic Béziers
// as keep every point within the minimum feature size of the true offset
// (Hermite fits that match the offset's ends and end tangents, split in
// half until close enough), joined smoothly to each other.
//
// Corners: where two curves meet at an angle, the offsets either overlap
// (the inside of the turn), where both are trimmed back to where they
// cross, or leave a gap (the outside), which `OffsetCorners` closes:
// `Extend` extends the two offsets until they meet, keeping a sharp corner
// sharp; `Round` adds an arc about the corner point (also a point the arc
// shares with the source), the true constant-distance offset. A corner
// beside a Bézier, or where extensions never meet, is always rounded.
//
// What is refused, leaving the sketch unchanged: a distance under the
// minimum feature size (`sketch.offset.distance`); an inset at or past a
// curve's radius of curvature, which would collapse or fold it, or a trim
// that consumes a curve (`sketch.offset.collapsed`, naming the source
// curve); a result that crosses itself or turns a loop inside out
// (`sketch.offset.self_crossing`). Untangling such loops is not attempted.
//
// The result is plain geometry with no constraints, and no link to its
// source beyond the shared centre points; offset_curves_linked() below adds
// the constraints that hold it (decision 0044).

#include <span>
#include <string>
#include <vector>

#include "vs/core/settings.hpp"
#include "vs/sketch/sketch.hpp"

namespace vs::sketch {

enum class OffsetCorners { Extend, Round };

// How a Bézier's offset is made: `Fit`, Béziers within the minimum feature
// size of the true offset (as many as that takes); `ControlPolygon`, one
// Bézier whose control polygon is the source's moved sideways (exact at the
// ends, in position and direction, and approximate between them: the
// linked offset's choice, decision 0044).
enum class OffsetBeziers { Fit, ControlPolygon };

struct OffsetOptions {
  // How far, in mm. Positive: outward for a closed chain, to the left for
  // an open one. Negative: inward, or to the right.
  double distance = 1.0;
  OffsetCorners corners = OffsetCorners::Extend;
  OffsetBeziers beziers = OffsetBeziers::Fit;
};

// One chain of curves in travel order.
struct OffsetChain {
  std::vector<Id> curves;
  // Whether each curve runs from its end to its start along the chain.
  std::vector<bool> reversed;
  bool closed = false;
};

// Orders `curves` (lines, arcs, Béziers, circles; anything else is
// `sketch.offset.not_curve`) into chains. An open chain starts at the loose
// end of the earliest of its curves in sketch order; a loop starts at the
// earliest curve's start and runs along it. `sketch.offset.empty` when no
// curve is given.
Result<std::vector<OffsetChain>> offset_chains(const Sketch& sketch, std::span<const Id> curves);

// Grows a selection to whole chains: every curve joined to a selected one
// through end points where exactly two curves meet (all of the sketch's
// curves counting, so a chain stops where it branches). Points and
// constraints among `ids` are dropped; curves come back in sketch order.
std::vector<Id> connected_curves(const Sketch& sketch, std::span<const Id> ids);

// One curve added by an offset, oriented along its chain.
struct OffsetPiece {
  Id curve;
  // The source curve it offsets, or for a corner arc the source's corner
  // point (its centre).
  Id source;
  bool corner = false;
  // The curve's end points in travel order (null for a circle).
  Id start;
  Id end;
};

// The offset of one chain.
struct OffsetPath {
  OffsetChain source;
  std::vector<OffsetPiece> pieces;
};

struct SketchOffset {
  // The curves added, chain by chain in travel order.
  std::vector<Id> curves;
  // The points added (curve ends and Bézier handles).
  std::vector<Id> points;
  // The same curves chain by chain, with their sources.
  std::vector<OffsetPath> paths;
};

// Adds the offset of `curves` to `sketch`. On error the sketch is unchanged.
Result<SketchOffset> offset_curves(Sketch& sketch, std::span<const Id> curves,
                                   const OffsetOptions& options,
                                   const core::ProductSettings& settings =
                                       core::ProductSettings::defaults());

// --- linked offsets (decision 0044) --------------------------------------
//
// The same offset, held to its source by constraints, so that moving the
// source or changing one dimension moves the offset with it: the tool for
// thickening an open curve into a wall to revolve or extrude.
//
// Every offset line is Parallel to its source and every offset arc shares
// its source's centre. Where an offset point sits square off a source point
// (open ends, smooth joints, both ends of a corner arc), a line from the
// source point to it is held square to the source (Perpendicular to a line,
// through an arc's or circle's centre) at the offset distance; curves with
// no such point get one, on a construction line from their source's start.
// The first of these lines carries the one driving dimension (a Distance
// on the line, the offset's absolute distance, with `expression` if given);
// every other is Equal to it. Sharp corners (extended or trimmed) need
// nothing more: they are where the neighbouring offsets meet.
//
// With `close_ends`, the lines at an open chain's two ends are real
// geometry, closing the source and its offset into one loop (a wall);
// otherwise they are construction like the rest. The constraints are
// chosen so that, with the source held, the offset has no freedom left and
// no constraint repeats another.
//
// A Bézier's offset is one Bézier on its control polygon
// (`OffsetBeziers::ControlPolygon`): its ends pinned like any other, each
// handle Parallel to the source's (or its inner point held square off the
// source's, when the polygon barely turns there), and the middle leg
// Parallel to the source's, at the distance, through construction lines
// along the legs. It is exact at the ends and approximate between them;
// `bezier_deviation` says by how much. A Bézier with a handle of no length,
// or whose offset is trimmed at an inside corner, is refused
// (`sketch.offset.not_linkable`, naming the curve). Everything
// offset_curves() refuses is refused too. On error the sketch is unchanged.

struct LinkedOffsetOptions {
  OffsetOptions offset;
  bool close_ends = true;
  // The driving dimension's expression (for example a variable's name);
  // empty for a plain value.
  std::string expression{};
};

struct LinkedOffset {
  SketchOffset offset;
  // The lines closing open chains' ends (`close_ends`), two per chain.
  std::vector<Id> caps;
  // Construction lines and points added to hold the offset.
  std::vector<Id> construction;
  // Every constraint added.
  std::vector<Id> constraints;
  // The driving dimension: a Distance (length) on a cap or construction line.
  Id thickness;
  // How far the Béziers' offsets stray from a true offset (their control
  // polygons are held, not their curves), mm; 0 without Béziers.
  double bezier_deviation = 0.0;
};

Result<LinkedOffset> offset_curves_linked(Sketch& sketch, std::span<const Id> curves,
                                          const LinkedOffsetOptions& options,
                                          const core::ProductSettings& settings =
                                              core::ProductSettings::defaults());

}  // namespace vs::sketch
