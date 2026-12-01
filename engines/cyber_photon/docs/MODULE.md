# cyber_photon — module contract

**Kind:** graphics
**Layer:** 3
**Order:** 33
**Status:** active
**Owner:** @TheCyberKiddd

## Purpose

The Photon real-time ray tracer: analytic primitives with metallic-roughness PBR and procedural materials, a physically based sky and sun, analytic soft sun shadows and contact occlusion, traced mirror, glass and glossy reflections, probe-volume diffuse global illumination, temporal super-resolution (or in-frame edge anti-aliasing), bloom, auto exposure, and filmic tone mapping. Lighting is computed for the current frame; diffuse GI persists in world-space probes, and temporal history is used for anti-aliasing and upscaling (ADR 0034, 0039). Scalability tiers and dynamic resolution adapt quality to a GPU frame budget (ADR 0036).

## Public API

`include/cyber/photon/`

Only headers under this path are public. Everything under `src/` is private.
Public headers must compile on their own and must not include another module's
private headers.

## Dependencies

Allowed: cyber_core, cyber_memory, cyber_platform, cyber_rhi

Forbidden: cyber_graphics, cyber_software_renderer

Dependencies are one-way. A module may depend only on modules with a lower
`order` value, or on a declared contract such as `cybergraphics_api`.

## Invariants

- Renders exactly the scene description it is given; it never owns or animates objects.
- Diffuse GI persists in world-space probes; temporal history is used only for
  anti-aliasing and upscaling.
- Shaders are compiled offline and embedded; no runtime shader compilation.
- Direct3D 12 only until the HLSL path compiles to SPIR-V for these shaders.

## Non-goals

- Triangle meshes (the forward renderer in cyber_renderer).
- Windows, input, and cameras (hosts and samples).
- Asset loading.

## Tests

`photon_scalability`: the tier controller against simulated GPUs (no GPU needed). Headless renders through the cyber_photon_renderer plugin (frame produced, sky and lit surfaces present, numbered frame capture, a still view settling, the render size inside a fixed tier's range, a reduced render size filling the image, `CG_QUALITY_AUTO` reporting its tier), plus the photon_live sample captures.

## Budgets

Reference measurement: Intel HD Graphics 530, 1170x800, Auto, 17.6 ms GPU while moving (CHANGELOG.md). Results vary by scene, driver and quality settings.

## Roadmap

Next: triangle-mesh tracing, then shared-texture presentation for hosts with a
GPU UI.
