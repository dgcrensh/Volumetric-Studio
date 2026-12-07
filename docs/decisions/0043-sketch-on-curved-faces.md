# 0043: Sketching on curved faces

Nov 30, 2026 · S3

## Questions

1. Can a sketch start on a curved face, such as the side a revolve makes?
2. How do the sketch's coordinates map onto a surface that isn't flat?
3. How does the person say where on the face the sketch goes?

## Decisions

**Revolves name their sides.** Until now a revolve named only the flat
ends of a partial turn, so its curved sides couldn't be referred to or
picked. Each profile curve now names the face it turns into,
`side:<curve id>` like an extrude's: a line across the axis makes a flat
ring (a plane), a line along it a cylinder, and anything else (a cone, a
sphere, a torus, the surface a Bézier turns into) is found again by
three sampled points and their normals, a quarter, half and three
quarters along the curve, turned half way round (decision 0040's
mechanism). A line on the axis makes no face. Volumes bounded by a
revolve now hash these names into their cache keys, so their keys change
once.

**A sketch on a curved face lies on its tangent plane.** The person chose
this over wrapping the sketch onto the surface. Mainstream CAD does the
same (wrapping, where offered, starts from a sketch on a tangent plane),
and everything that takes a sketch (extrude, cut, through all, revolve)
works from it unchanged. Wrapping would need a new feature and is exact
only on developable faces (cylinders and cones); it is not planned.

**Where: a spot in the face's own (u, v).** `SketchFeature::spot` holds two
Params, each from 0 to 1 across the face as the feature made it
(`FaceSource`: the tool's face, and whether the name faces the other
way, as a cut's does), mapped through the face's UV bounds
(`kernel::face_frame_at()`). On a revolve's side u goes round the axis
(0 is the profile, 1 the end of the turn) and v along the profile curve,
so the spot follows the dimensions: widen the profile and the sketch
moves out with the wall. The sketch's origin is that point, its normal
the face's outward normal (out of the material), its x axis the u
direction (round the axis) and y = normal × x. Where u doesn't move the
point (a pole), x falls back to v, then to `frame_for()`. Spots outside
0 to 1 are `feature.sketch.bad_spot`. The spot is written to files only
when it isn't the default (0.5, 0.5), so existing files and hashes don't
change. Rejected: a 3D point (breaks when the face moves), absolute
surface parameters (angles and lengths that mean nothing to the person),
and a separate tangent datum plane (two features for one intent).

**Datums still need flat faces.** A datum plane offset from a curved
face, an up-to-plane end on one, and the like stay
`feature.reference.wrong_kind`. A curved face with no source (none today:
pattern copies carry a transformed copy of theirs) is the same.

**In the app.** The sketch dialog lists curved faces after the planes
(`ReferenceChoices::tangent_planes`, `sketch_planes()`) and has two
fields, "Spot around (u)" and "Spot along (v)", enabled for a curved face.
Picking a curved face sets both from where the click hit it: the
viewport passes the hit point (`PickedPart::point`) and `spot_on()`
projects it onto the source face (`kernel::face_spot_at()`), rounded to a
ten-thousandth.

## Tests

`vs_feature/tests/test_curved_sketch.cpp` (revolve side names, tangent
frames on cylinders, cones and spheres, cuts, partial turns, following a
dimension, refusals, files), the Bézier and fillet suites' former
refusals turned round, and `vs_app_core_tests "[curved]"` (the offered
choice and a pick's spot).
