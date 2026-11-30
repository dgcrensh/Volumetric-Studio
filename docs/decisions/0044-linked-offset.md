# 0044: Thicken, an offset held by constraints

Nov 30, 2026 · builds on decision 0041

## Question

Dallas's usual workflow is: draw a curve, close it into a wall, revolve
it. Offset (0041) makes the parallel copy but adds no constraints, so the
wall then needs end lines, Parallel and distance constraints by hand, and
changing the curve or the thickness means doing it again. Was there a
better way already, and if not, how should a linked offset work?

There wasn't: Offset is the only tool that makes a parallel copy, and
nothing closes or constrains it.

## Decisions

**A second tool, the first unchanged.** `offset_curves_linked()`
(`vs/sketch/offset.hpp`) runs `offset_curves()` with the same options and
geometry, then adds constraints; the Sketch tab's Modify group gets
Thicken (`sketch_thicken`) beside Offset. It opens the same dialog with
`linked` set: Thickness instead of Distance, and "Close open ends" (on by
default). Offset itself is untouched. `SketchOffset::paths` now also
says, chain by chain, which source curve (or corner point) each added
curve offsets, and its ends in travel order.

**What holds it.** Every offset line is Parallel to its source; every
offset arc already shares its source's centre (0041). The distance is held
at the points that sit square off a source point (open ends, smooth
joints, both ends of a corner arc): a line from the source point to the
offset point, square to the source (Perpendicular to a line, or through an
arc's or circle's centre). A curve with no such point (a line or arc
between two sharp corners) gets a construction line from its source's
start to a point on it. A circle gets a horizontal construction line
through its centre. Sharp corners need nothing more: they are where the
neighbouring offsets meet.

**One driving dimension.** The first of those lines (an open chain's start
cap, so the one a person sees) carries a Distance (length) equal to the
offset's absolute distance; every other one is Equal to it. The dimension
can take an expression, as every sketch dimension can, so a wall can follow
a variable such as `wall`. Lines rather than PlaneGCS's point-to-line
distance because only lengths and radii can be Equal.

**No freedom, nothing repeated.** Counted per point: a held point has two
constraints, a corner point is fixed by its two curves, a line needs a
direction and a distance, an arc only its radius. A line with both ends
held needs no Parallel. An arc with both ends held would fix its radius
twice, so the line at its forward end (along the chain) keeps only its
square constraint; each joint is the forward end of one curve at most. The
tests check through the solver that, with the source fixed, every case
solves with no degrees of freedom left and nothing redundant or
conflicting, and that changing the thickness or moving a source point gives
what a plain offset of the changed source gives.

**Caps.** With "Close open ends", an open chain's two end lines are real
geometry, so the curve and its offset make one closed profile. Without it
they are construction like the other holding lines.

**Béziers are refused** (`sketch.offset.not_linkable`, naming the curve):
their offset is a fit, which no constraint can hold. The message points to
the plain Offset. Everything Offset refuses, Thicken refuses too.

## Tests

`libs/vs_sketch/tests/test_linked_offset.cpp` (a line, an L both ways with
both corners, a line and a tangent arc, an S of two arcs, a U whose middle
line has two sharp corners, an arc between sharp corners, a rectangle, a
slot and a circle with no caps, construction ends and an expression, the
refusals, a dome section); `apps/vs_app/tests/test_sketch_editor.cpp` (one
undo step, the dimension drives the wall), `test_tool_catalog.cpp`
(availability) and `test_offset_ui.cpp` (the Thicken dialog).
