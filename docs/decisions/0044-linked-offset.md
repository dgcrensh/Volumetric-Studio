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

**Béziers follow their control polygon.** A Bézier's true offset isn't a
Bézier, and Offset fits it with several (0041), which no constraint can
hold. Dallas asked for the control points to be held instead, so Thicken
offsets a Bézier as one Bézier on the source's control polygon moved
sideways (`OffsetBeziers::ControlPolygon`, also available to
`offset_curves()`): its ends square off the source's ends along the
handles (so pinned like any other end, through a construction line along
the handle), each inner point where its handle's offset meets the middle
leg's offset (Tiller and Hanson's construction). Constraints: each handle
of the offset Parallel to the source's, the middle legs Parallel, and the
middle leg at the distance through a construction foot; construction lines
lie along the legs of both polygons. Where the polygon turns by less than
10 degrees at an inner point, the meeting would be ill-conditioned (and
undefined when straight), so that inner point instead moves square off the
source's along its handle, at the distance, and the middle leg only stays
Parallel. The counts still leave no freedom and nothing repeated.

The result is exact at the ends, in position and direction, and
approximate between them: measured at a 1.5 mm thickness, 0.001 to 0.08 mm
on gentle 50 mm curves, but about 1 mm on a strongly S-shaped one (whose
handles cross the curve), growing roughly in proportion to the thickness. `LinkedOffset::bezier_deviation` measures it and
the dialog says it. A Bézier with a handle of no length (no direction to
hold), or whose offset an inside corner trims (its ends no longer square
off the source), is refused (`sketch.offset.not_linkable`, naming it).
Everything Offset refuses, Thicken refuses too.

**Large jumps.** A point held square off its source at a distance has a
mirror image on the other side; moving the source further than the
thickness in one solve can land on it, as in any constrained sketch. Undo
puts it back.

## Tests

`libs/vs_sketch/tests/test_linked_offset.cpp` (a line, an L both ways with
both corners, a line and a tangent arc, an S of two arcs, a U whose middle
line has two sharp corners, an arc between sharp corners, a rectangle, a
slot and a circle with no caps, construction ends and an expression,
Béziers whose inner points meet or move each way, a line into a Bézier, a
closed loop of Béziers, the refusals, a dome section; every case held with
the source fixed shows no freedom and nothing redundant, and changing the
thickness or moving the source matches a plain offset of the result); `apps/vs_app/tests/test_sketch_editor.cpp` (one
undo step, the dimension drives the wall), `test_tool_catalog.cpp`
(availability) and `test_offset_ui.cpp` (the Thicken dialog). Thicken of a
Bézier in the editor is tested too.
