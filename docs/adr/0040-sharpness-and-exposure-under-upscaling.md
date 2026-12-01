# 0040 — Sharp detail under temporal upscaling, and a brighter default exposure

- **Status:** accepted
- **Date:** 2026-11-30
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0036 (automatic scalability), ADR 0037 (filmic default
  look), ADR 0039 (temporal super resolution)

## Context

On a low-end GPU (Intel HD 530, 1170x800, 60 fps) Auto runs the Low tier at
its 40% render-scale floor. Three things made that image soft and grey:

1. **Material detail filtered to the render pixel.** Procedural patterns are
   filtered to `materialFootprint` render pixels (2.0 on Low). At 40% that is
   five screen pixels, so the floor's tile lines disappeared even in a still
   view, although temporal super resolution can resolve detail down to the
   screen pixel.
2. **Bilinear history in motion.** Inside a surface the history was read
   bilinearly every frame. Each frame of camera motion resampled it again, so
   moving views lost detail progressively.
3. **Dim exposure and a grey sky.** Auto exposure metered to 0.16 with no
   bias: sunlit ground of albedo 0.3 showed at about 119/255. The atmosphere's
   aerosol density, three times the standard clear sky, turned the sky above
   the horizon grey.

## Decision

1. Under temporal upscaling, materials filter detail to one screen pixel
   (`kTemporalMaterialFootprint`). `Footprint.y` carries the factor
   `render / screen`, so every material filter sees the screen-pixel width.
   This is the procedural form of Unreal's TSR mip bias,
   `log2(render / screen)`. Without temporal upscaling the tier's
   `materialFootprint` applies as before.
2. In motion, where all four history texels belong to the surface, the
   history is read with the Catmull-Rom filter (`SampleHistory`), as Unreal's
   TAA and TSR do. At silhouettes the depth-matched bilinear read stays, so
   colour never smears across an edge. The colour clip removes the filter's
   overshoot.
3. Auto exposure meters to 18% grey with a bias of 1.5 (about +0.6 EV).
   Unreal's default of +1 EV was measured on the default level and washed out
   views dominated by light ground. The aerosol density is twice the standard
   clear sky.

## Consequences

- The default level at 40% render scale keeps its secondary tile lines in
  still and moving views. Frame cost is unchanged (Auto Low, HD 530, 60 fps
  budget: 16.3 ms moving, before 16.1 ms). In motion the Catmull-Rom read adds
  five texture taps per pixel.
- Detail finer than a render pixel now depends on the temporal history. It
  can show slight crawl in the first frames after a disocclusion, as in
  Unreal.
- Sunlit ground of albedo 0.3 shows at about 160/255, the sky is a deeper
  blue, and the sun is slightly warmer.
- Still open: the render scale itself. At full resolution the per-pixel
  passes cost about 49 ms on the HD 530 (shade 20.5, sun and occlusion 8.1,
  TSR 7.1, visibility 6.2). A 60 fps budget therefore stays at the 40% floor.
  Raising the floor means making shading cheaper (probe lighting at reduced
  resolution, a rasterised visibility pass), not moving the floor.
