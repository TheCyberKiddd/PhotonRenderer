# 0037 — Filmic default look: tone curve, sky calibration, height fog, sharpening, grid

- **Status:** accepted
- **Date:** 2026-11-29
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0034 (deterministic per-frame renderer), ADR 0036
  (automatic scalability), Cyber Engine ADR 0014

## Context

Side by side with Unreal Engine's default level, Photon's frames looked flat
and dark: the sky was a dim teal band, shadows were brown and murky, an
infinite floor met the sky in a hard line, and frames upscaled by dynamic
resolution were soft. Measured with the sky model alone (sun 40° up, strength
10), the sky delivered about 12% of the light on an upward surface; clear
skies measure around 20–25%, which is also what Unreal's Sky Atmosphere and
Sky Light deliver by default. The image went through Hill's ACES fit plus a
10% saturation boost, which skews bright blues towards cyan.

## Decision

1. **Tone mapping** uses the ACES-derived parametric filmic curve that film
   style engines ship (Unreal's "Filmic" defaults: slope 0.88, toe 0.55,
   shoulder 0.26, black clip 0, white clip 0.04), applied per channel in the
   ACEScg (AP1) primaries with the reference transform's desaturation before
   (0.96) and after (0.93) the curve. The extra saturation boost is removed.
2. **Sky**: the constant that stands in for multiple scattering is raised from
   1.35 to 2.6, calibrated so a 40° sun gives a diffuse share of about 20% of
   the light on the ground. The ambient SH and the probes follow
   automatically, so shadows are lit by a brighter, bluer sky.
3. **Exponential height fog is on by default** (`RenderSettings::fog = true`,
   density 0.0045, falloff 0.12): light near the camera, fully hazed at the
   horizon, so the ground fades into the sky.
4. **Upscale sharpening**: when the render resolution is below the screen,
   the upscale uses Keys' bicubic with a deeper negative lobe instead of
   Catmull-Rom (`RenderSettings::sharpen` 0..1 maps a = -0.5..-1; default 0.5
   gives a = -0.75), clamped to the range of its five taps so it cannot ring.
   Native-resolution frames are untouched.
5. **Grid pattern** (`Pattern::Grid`, `CG_PATTERN_GRID`, appended): a
   world-aligned level-design grid on the two axes each face spans, a line
   every `pattern_scale` metres and a stronger one every fourth, in
   `pattern_color`, over a faint mottle. Lines are box-filtered analytically
   over the pixel footprint, so they never alias or shimmer and fade to their
   average coverage in the distance.

## Consequences

- Every scene is brighter in shadow and bluer in fill light; auto exposure
  compensates for the overall level. Hosts that want the old look can turn fog
  off and set exposure compensation.
- Sharpening costs nothing: the same five taps as Catmull-Rom. (A separate
  contrast-adaptive sharpen pass was tried first; on an Intel HD 530 it took
  the present pass from about 2 to 4 ms.)
- Fog takes its colour from the sky LUT at the horizon in the ray's azimuth
  plus 5% of the sun's forward lobe; the earlier ambient-plus-phase colour went
  dark grey looking away from the sun and drew a band along the horizon. Fog
  therefore lives in scene.hlsl, next to the sky lookup.
- `CG_PATTERN_GRID` is an appended value: older hosts never send it, and the
  plugin maps unknown values to no pattern as before.
