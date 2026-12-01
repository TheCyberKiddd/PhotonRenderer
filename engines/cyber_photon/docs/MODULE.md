# cyber_photon — module contract

**Kind:** graphics
**Layer:** 3
**Order:** 33
**Status:** active
**Owner:** @TheCyberKiddd

## Purpose

The Photon real-time ray tracer: analytic primitives with metallic-roughness PBR and procedural materials, a physically based sky and sun, analytic soft sun shadows and contact occlusion, traced mirror, glass and glossy reflections, probe-volume diffuse global illumination, in-frame edge anti-aliasing, bloom, auto exposure, and ACES tone mapping. Every frame is a complete image of its own (ADR 0034). It renders in real time: every frame is a finished image, temporal histories are bounded to about half a second, and dynamic resolution holds a GPU frame budget (ADR 0033).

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
- Every pass advances with elapsed time and a frame index, so captures are reproducible.
- Shaders are compiled offline and embedded; no runtime shader compilation.
- Direct3D 12 only until the HLSL path compiles to SPIR-V for these shaders.

## Non-goals

- Triangle meshes (the forward renderer in cyber_renderer).
- Windows, input, and cameras (hosts and samples).
- Asset loading.

## Tests

`photon_scalability`: the tier controller against simulated GPUs (no GPU needed). Headless renders through the cyber_photon_renderer plugin (frame produced, sky and lit surfaces present, numbered frame capture, a still view settling, the render size inside a fixed tier's range, a reduced render size filling the image, `CG_QUALITY_AUTO` reporting its tier), plus the photon_live sample captures.

## Budgets

Intel HD Graphics 530, 1170x800, default scene, 60 fps budget: Auto settles on Low and holds about 62 fps (15 ms GPU, worst frame 18 ms); a fixed Cinematic tier runs at about 37 fps at the 50% floor. Cinematic at full resolution: 68 ms.

## Roadmap

Phases 35.
