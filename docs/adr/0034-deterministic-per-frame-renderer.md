# 0034 — Deterministic per-frame renderer

- **Status:** accepted
- **Date:** 2026-11-29
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0033 (real-time frame model), ADR 0032 (pass layout),
  Cyber Engine ADR 0011 (real-time viewport)
- **Supersedes:** the temporal parts of ADR 0033 (lighting history, radiance
  cache, denoiser, TAA/TSR)

## Context

ADR 0033 bounded every history to half a second, but the frame was still built
over time: path-traced lighting averaged up to 32 frames, the denoiser hid the
noise of the young history, and TSR rebuilt detail at 50% screen percentage. A
moving camera therefore saw a visibly softer image than a still one, and the
image changed for half a second after the camera stopped. In a game the camera
is nearly always moving, so the moving frame is the one that matters.

Cinematic at 1170×800 on an Intel HD Graphics 530 at full resolution took
170 ms (per pass: visibility and materials 11.9, shadow penumbra filter 9.8,
reflections 4.5, path tracing 87, denoise 34, composite 8, TSR 4.9).

## Decision

Every frame is a complete image of its own. Nothing on screen accumulates
over frames, so a moving view and a still one are the same image.

1. **Primary visibility at the render resolution through each pixel's
   centre.** Procedural materials are filtered to the pixel footprint
   (`QualitySettings::materialFootprint`, 1.5 px) so they do not shimmer
   without a temporal filter.
2. **Diffuse global illumination from a world-space irradiance probe volume**
   (dynamic diffuse GI: octahedral irradiance and distance maps, up to
   `kMaxProbes` = 4096) in place of per-pixel path tracing, the radiance cache
   and the denoiser. Probes update only while the light or the scene changes
   (`probeRaysPerFrame` budget). Once the light is still they freeze, so a
   still view stops changing entirely.
3. **Analytic sun visibility and contact occlusion** (`lightvis.hlsl`) in
   place of ray-traced shadows plus a penumbra filter: soft shadows exact for
   spheres and approximated for boxes and cylinders, computed in one pass with
   no noise.
4. **Glossy reflections at a reduced resolution**: one ray along each lobe's
   dominant direction, then an edge-aware blur as wide as the lobe
   (`glossy_filter.hlsl`). Mirror and glass reflections are traced at the
   render resolution.
5. **Edge anti-aliasing inside the frame** (`edge.hlsl`): the shading pass
   lists edge pixels, and each one traces 4, 8 or 16 sub-pixel geometry rays
   (`edgeSamples`) and resolves true coverage, reusing neighbouring shading
   (indirect dispatch). There is no TAA or TSR.
6. **Bloom and auto exposure from the current frame only.**
7. **Settled = probes frozen and exposure adapted**: `kSettleSeconds` = 2 s,
   at least `kSettledFrames` = 16 frames.
8. **`QualitySettings`** (edge samples, maximum screen scale up to 2× for
   supersampling, probe spacing and rays, material footprint) separates what
   the frame spends GPU time on from the scene's look (`RenderSettings`).
   The tier controller that picks them is ADR 0036.

## Consequences

### Positive

- Cinematic, 1170×800, HD 530, at full resolution: **68 ms** (was 170 ms),
  2.5× faster. The moving frame is as crisp as the still one.
- With the 60 fps budget (dynamic resolution at its 50% floor): 19.6 ms GPU,
  48 fps moving (was 20.6 ms, 45.6 fps).
- No noise, no ghosting, no disocclusion artefacts, and no history to reset on
  cuts.

### Negative

- Diffuse GI is probe-resolution: fine indirect shadows smaller than the
  probe spacing are lost (contact occlusion covers the closest ones).
- Box and cylinder sun penumbrae are approximations, not exact.
- Edge AA resolves silhouettes, creases and edges seen in mirrors and glass
  (amended 2026-11-29). Sun shadow edges are filtered to the pixel footprint
  (at least ~1.5 px wide), and other shading inside a surface relies on
  footprint filtering.
- Remaining hot spots at full resolution: shading 16 ms, glossy and its
  filter 23 ms (Cinematic), reflections 7, edge AA 7, visibility 7.

## Alternatives considered

| Alternative | Why not |
|---|---|
| Keep path tracing with ADR 0033's bounded history | The moving frame stays softer than the still one, and the denoiser alone cost 34 ms. |
| TAA/TSR for anti-aliasing | Blurs in motion, which is exactly the complaint. Edge supersampling stays sharp. |
| Screen-space GI | Misses off-screen light and changes as the camera turns. World-space probes stay stable. |
| Lower presets to gain speed | Changes the look. Resolution and quality settings are traded instead. |

## Follow-up

- Done in ADR 0036: automatic tiers remembered per adapter, replacing
  `DynamicResolution` in the plugin.
- Glossy pass cost at Cinematic, then shading.
