# cyber_photon

**Status:** active · **Layer:** 3 · **Kind:** graphics

The Photon real-time ray tracer: analytic primitives with metallic-roughness PBR and procedural materials, a physically based sky and sun, analytic soft sun shadows and contact occlusion, traced mirror, glass and glossy reflections, probe-volume diffuse global illumination, temporal super resolution (anti-aliasing and upscaling, ADR 0039), bloom, auto exposure, and ACES tone mapping. Lighting is computed per frame (ADR 0034); anti-aliasing accumulates over jittered frames (ADR 0039).

The binding contract for this module lives in [docs/MODULE.md](docs/MODULE.md).
Read it before adding code or changing a public header.

## Layout

- `include/cyber/photon/` — public headers, self-contained.
  - `live_renderer.h` — `LiveRenderer`: device-side state, quality settings, frame submission.
  - `scalability.h` — `Scalability`: quality tiers and the controller that
    holds a GPU frame budget, picking the tier automatically (ADR 0036).
  - `dynamic_resolution.h` — `DynamicResolution`: holds a GPU frame budget by
    steering screen percentage and lighting resolution (ADR 0033).
  - `scene.h` — shapes, materials, the sun, and the showcase scene.
  - `sky.h` — the physical sky model shared by the CPU and the shaders.
  - `math.h` — the small vector and matrix types the renderer uses.
- `src/` — private implementation.
- `shaders/` — HLSL, compiled with fxc at build time and embedded as
  `photon_shaders.h` (`cmake/embed_shaders.cmake`).

## Consumers

- `samples/21_photon_live` — the interactive showcase with the performance engine.
- `plugins/photon_renderer_plugin.cpp` — the headless `cyber_photon_renderer`
  plugin that Cyber Engine loads through the C ABI ([plugin ABI](../../docs/plugin-abi.md),
  ADR 0031).

## Pipeline cache

Pass a file path to `LiveRenderer::Create` to keep compiled pipelines between
runs. The first creation on a machine compiles every pipeline (about 16 s on an
Intel HD Graphics 530); later creations load them in about 0.13 s.

## Requirements

Direct3D 12 and the Windows SDK's fxc. Without them the module is not built and
the plugin is unavailable.

## Roadmap

Phase 35: triangle mesh tracing, then shared-texture presentation for hosts with
a GPU UI.
