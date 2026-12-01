# 0039 — Temporal super resolution replaces per-edge supersampling

- **Status:** accepted (supersedes ADR 0034's "nothing accumulates over
  frames" for anti-aliasing; lighting remains per frame)
- **Date:** 2026-11-29
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0034, ADR 0036, ADR 0038, Cyber Engine ADR 0016

## Context

ADR 0034 anti-aliased each frame on its own: the shading pass listed edge
pixels and an edge pass traced 4–16 sub-pixel rays for each. It cost 5–7 ms
on an Intel HD 530 and only covered silhouettes and creases: shadow
outlines, procedural lines and anything upscaled by dynamic resolution
(which on that GPU always runs at its 50% floor) still showed the render
grid as stair steps that crawled while the camera moved. Unreal anti-aliases
everything with one temporal pass that also upscales (TAAU, then TSR).

## Decision

1. Every frame's primary rays go through a sub-pixel offset (Halton 2, 3,
   16 phases; `Jitter`, applied in `RenderRayDir` so every pass that rebuilds
   positions from the G-buffer agrees).
2. `tsr.hlsl` runs at the screen resolution after shading:
   - this frame: a 3x3 of jittered render samples per screen pixel, from a
     shared tile sized to the upscale, in tone-compressed YCoCg, weighted by a
     window 1.2 *screen* pixels wide (Unreal's TAAU sizes it in output
     pixels): when upscaling, a frame's samples reach only some pixels, which
     take them in proportion (`alpha = 0.12 * weight`), so a still view
     converges to full screen resolution;
   - motion: the nearest surface in the 3x3 is reprojected through the
     previous camera and, for objects, through their previous transform
     (per-object motion), and that motion is applied to the pixel's own
     centre;
   - history: the four texels around the previous position, each kept only
     when it held this surface (the history's alpha stores each pixel's
     distance); none matching means disoccluded. Only matching texels are
     blended, so a silhouette the view moved past never smears into the
     surface behind it;
   - rejection: clipped to the neighbourhood's full colour range (a variance
     box cuts the minority side of an upscaled edge every frame and brings
     the stairs back); disoccluded pixels clip to mean ± sigma and take half
     of this frame, reconstructed with a wider (2.5 render pixel) filter so
     newly revealed surfaces are smooth at once. How much the history moved
     is measured in absolute units: a flat area's range is nearly a point,
     and a ratio against it rejected the history of every flat surface;
   - present sharpens the output with a contrast-adaptive cross (the history
     itself stays unsharpened).
3. The present pass shows the history (`FLAG_TEMPORAL`); bloom and exposure
   still read the render-resolution image. The edge pass and the edge list
   are skipped (`RenderSettings::temporalUpscaling`, default on; off restores
   ADR 0034's path). Shadow outlines go back to 1.5 render pixels (ADR 0038's
   2.5 applies only without temporal upscaling).
4. The history resets on the first frame, a resize, a scene rebuild, or
   after frames without it. Changing a material is a lighting change, not a
   rebuild (the plugin had restarted the history and every probe on each
   frame of an object drag, because hosts re-send unchanged materials).
5. Auto's Low tier may render down to 40% per axis (temporal reconstruction
   at 2.5x); fixed tiers keep the 50% floor.
6. The filmic tone curve is evaluated as a rational fit (worst error 1.2/255
   in sRGB) instead of its logarithms and exponentials.
7. `PHOTON_TSR_DEBUG=<frame>` shows that frame's decisions (red disoccluded,
   blue no history, green history clipped).
## Consequences

- Intel HD 530, 1170x800, Auto (Low, 40–50% render scale): every edge, shadow
  outline and grid line is smooth, still and moving; dragging an object
  changes only that object and its shadow between frames (1.2% of pixels,
  was 3.5% with the whole scene flickering). GPU frame 16.5 ms moving,
  15.2 ms still (55 fps); the TSR pass is about 6 ms of it.
- A frame is no longer independent of the previous ones: captures of a
  single frame right after a cut show the unaccumulated image.