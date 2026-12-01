# 0041 — Exact box shadow outlines, and history that holds at silhouettes

- **Status:** accepted
- **Date:** 2026-11-30
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0034 (deterministic per-frame lighting), ADR 0038 (shadow
  outline filter width), ADR 0039 (temporal super resolution), ADR 0040

## Context

Two artefacts remained in the default level on an Intel HD 530:

1. **Saw-toothed shadow outlines.** The sun visibility of a box came from a
   golden-section search of min distance(t) / t along the ray towards the
   sun, nine steps over the bounding sphere's span. Where the ray grazes the
   outline, distance(t) has a kink at its minimum, so the error of the found
   angle is first order in the final bracket: about 0.16 m over a 30 m wall,
   tens of times the filtered penumbra. Which side of the bracket won changed
   from pixel to pixel, so the outline came out as a regular sawtooth that no
   anti-aliasing could remove.
2. **Dotted, flickering outlines against the sky.** Temporal super
   resolution dilates depth (the nearest surface in the 3x3 neighbourhood
   carries the motion) and stored that dilated distance with the history.
   Next to a silhouette the jittered neighbourhood includes the object on
   some frames and not on others. The stored distance then alternated
   between the object and the sky, the history test called the pixel
   disoccluded every other frame, and the pixel was redrawn from one noisy
   frame. That shows as a row of dots along every outline that flickers.

## Decision

1. **Boxes are shadowed exactly** (`BoxSunAngle` in `lightvis.hlsl`). The
   ray towards the sun's centre is tested against the box's slabs (inside or
   outside the shadow), and the angle to the outline is the smallest angle to
   a silhouette edge, an edge between a face turned towards the point and one
   turned away. Each edge is a great-circle arc on the sphere of directions:
   the angle is to the arc's foot point, or to its nearer end. The distance
   to that point of the edge sizes the pixel-footprint filter (ADR 0038). The
   cost is about that of the search it replaces.
2. Cylinders and ellipsoids keep the search, with 20 steps instead of 9. The
   bracket ends at 1/15000 of the span, well inside the narrowest filtered
   penumbra.
3. **The history stores the pixel's own surface.** TSR stores the distance
   of the sample nearest the pixel's centre, not the dilated one. A history
   texel is accepted when its distance lies between the nearest surface
   around the pixel (reprojected with its motion) and the farthest (seen from
   the previous camera), with the 4% tolerance of ADR 0039. A pixel beside an
   edge then accepts either surface, while a surface that was in front and
   has moved away still falls outside the range and is rejected.
4. The default fog density is 0.0025 (was 0.0045): a clear day, with the
   horizon still hazed.

## Consequences

- Shadow outlines are straight and smooth at every render scale, still and
  moving. Measured on a close view of a box's shadow at 50% render scale.
- Silhouettes against the sky and against far surfaces are stable. Between
  two consecutive frames of the default level with an object being dragged,
  0.3% of pixels change (only the object and its shadow).
- Cost on the HD 530, Auto (Low, 40%), 1170x800, 60 fps budget, on the
  22-object default level: sun and occlusion 2.3 ms, TSR 8.1 ms, frame
  19.7 ms moving and 17.7 ms still. Part of the rise from ADR 0040's 16.3 ms
  comes from the larger level (22 objects instead of 14).
- Disocclusion is detected a little later at silhouettes, where a revealed
  surface lies within the range of the neighbourhood. The colour clip still
  catches those pixels.
