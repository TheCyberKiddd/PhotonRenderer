# 0031 — The path tracer ships as a headless renderer plugin with a persistent pipeline cache

- **Status:** accepted
- **Date:** 2026-11-24
- **Deciders:** @TheCyberKiddd
- **Related:** Phase 35, ADR 0003 (integration and packaging), ADR 0015
  (pipeline binding model), [plugin ABI](../plugin-abi.md)

## Context

The Photon hybrid path tracer lived inside the `21_photon_live` sample. Cyber
Engine needs it in its editor viewports, and the engine may only reach the
renderer through the stable C ABI (ADR 0003). Three problems stood in the way:

- The ABI could describe triangle meshes and basic materials, but not the
  path tracer's analytic shapes, metallic-roughness materials with
  transmission and procedural patterns, the physical sun, quality presets, or
  progressive refinement.
- An editor composites the viewport into its own UI, so it needs frames in host
  memory rather than a swapchain it does not own.
- Creating a device compiled every pipeline: about 16 s on an Intel HD
  Graphics 530, which no editor can spend on startup.

## Decision

1. The path tracer becomes the `cyber_photon` module (layer 3); the sample links
   it like any other consumer.
2. A new plugin product, `cyber_photon_renderer`, implements the ABI on top of
   it. The ABI gains appended, capability-gated entries for shapes, PBR
   materials, the environment, render settings, and frame information, and a
   `CG_CAPABILITY_HEADLESS` mode in which `capture_screenshot` returns the latest
   submitted frame in BGRA8. Version-1 entries are untouched.
3. The plugin is headless only. Presentation stays with the host.
4. `LiveRenderer::Create` accepts a pipeline cache path. It seeds an RHI
   pipeline cache from the file and writes it back after creation. The plugin
   stores it under `%LOCALAPPDATA%\Cyber Labs\Photon\pipelines.bin`.
5. The D3D12 backend keeps its own copy of a pipeline cache's seed data.
   `ID3D12PipelineLibrary` references the blob passed to it rather than copying
   it, so a borrowed seed freed by the caller corrupted the library.

## Consequences

### Positive

- The engine reaches the path tracer only through the C ABI, with no C++ types
  crossing it.
- A warm device starts in about 0.13 s instead of 16 s. Later runs of the sample
  start in 4 s instead of 24 s.
- Hosts can stop submitting once `get_frame_info` reports convergence, so an
  idle viewport costs no GPU time.
- A latent use-after-free in every D3D12 pipeline cache consumer is fixed and
  covered by a regression test.

### Negative

- Headless frames make one GPU-to-host copy per frame. At 1600×900 that is
  5.8 MB, well within the PCIe budget but not free.
- Triangle meshes are rejected until the path tracer traces them.

### Neutral

- Automatic exposure no longer meters the first two frames, which hold no
  history yet. Metering the empty first frame had faded every new view in from
  white.

## Alternatives considered

| Alternative | Why not |
|---|---|
| Let the engine link `cyber_photon` directly | Breaks ADR 0003: the engine would depend on the renderer's C++ API and rebuild with it. |
| Present into a child window the plugin owns | The editor draws overlays, gizmos, and popups over the viewport. Keeping the window in the host avoids airspace problems and keeps the plugin portable. |
| Compile pipelines lazily on first use | Moves the stall from startup to the first frame and still repeats it on every launch. |
| Cache compiled shaders only | Bytecode is already embedded. Driver compilation of pipeline state is the cost. |

## Follow-up

- Shared-texture presentation, so a host with a GPU UI can skip the read-back.
- Triangle mesh tracing, followed by the `create_mesh` entry on this plugin.
- Invalidate the cache file when the driver changes (D3D12 rejects a stale
  library, and the plugin then recompiles, but the stale file is kept).
