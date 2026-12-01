# Renderer plugin ABI

The public C header, [`include/cybergraphics/api.h`](../include/cybergraphics/api.h),
is the source of truth for the renderer plugin boundary. The ABI is intentionally
separate from the internal C++ module APIs.

## Loading and negotiation

Each renderer library exports exactly one entry point,
`cgGetPluginApi`. The host resolves it as `cg_get_plugin_api_fn` and supplies
the ABI version it supports and a zero-initialized `cg_plugin_api` whose `size`
is set to the number of bytes the host allocated and whose `version` is set to
the structure version it understands.

A plugin must reject an unsupported ABI major version with
`CG_ERROR_INCOMPATIBLE_VERSION`. On success, it fills only the table prefix
that fits in the caller's `size`; the returned `size` is the number of bytes
initialized and must never exceed the incoming capacity. It reports its table
version and leaves unknown appended entries untouched. The host must verify
that the returned size reaches every function it plans to call, then query
`cg_plugin_info` before creating resources. A missing optional capability or
function is not a successful substitute for the requested operation.

The single exported entry point has this declaration:

```c
CG_PLUGIN_EXPORT cg_result CG_CALL cgGetPluginApi(
    cg_uint32 requested_abi_version, cg_plugin_api* in_out_api);
```

`CG_PLUGIN_BUILD` enables the platform export annotation when compiling a
plugin. The host must keep the dynamic library loaded until after the device
and every object created by that plugin have been destroyed.

## Data, ownership, and lifetime

- ABI scalar types have explicit widths. Structures begin with `size` and
  `version`; callers initialize both before every call.
- Matrices are 16 column-major `float` values, matching CyberGraphics' math
  convention. Vectors and colors are tightly packed float arrays.
- Input arrays and strings are borrowed for the duration of the call only.
  Plugins copy data they need to retain. The host owns screenshot storage and
  supplies its capacity and row stride.
- Plugin-info names point to immutable plugin-owned storage and remain valid
  only while the library is loaded. Screenshot format and stride describe the
  caller's buffer; `required_bytes` reports the minimum capacity for the
  requested dimensions and format.
- Handles are opaque and belong to the plugin that created them. Do not mix
  handles between plugins or destroy a resource while a live object references
  it. Destroy child views, instances, and lights before their scene; destroy
  scenes and resources before the device.
- No C++ allocation, exception, RTTI, STL type, or ownership crosses the ABI.
  Plugins release all plugin-owned memory through the same module that
  allocated it.
- Recoverable errors are `cg_result` values. If an error callback was supplied
  at device creation, the plugin may provide a diagnostic message; the message
  is borrowed and valid only for the callback. Callbacks are synchronous on
  the calling thread and must not be used to call back into the plugin.
- A successful function must fully initialize its documented outputs. Failed
  calls leave output handles null and output sizes set when required to report
  capacity.

## Compatibility rules

ABI version 1 fixes the calling convention, result codes, handle semantics, and
the existing function-table order. Never reorder or change the meaning of an
existing entry. Add optional entries only at the end of the table and gate
their use by the returned table size and capability bits. An incompatible
calling convention or changed existing entry requires a new ABI major version.

Structure versions identify layout generations. Additive fields are appended;
read a field only when `size` covers that field. Unknown trailing bytes are
ignored. ABI version 1 operations require the fields they read. The software renderer
accepts the original `cg_device_desc` prefix ending before `native_window`;
presentation-capable plugins require the appended field and must reject a
missing or null native surface. Future structure extensions must preserve the
version-1 prefix and explicitly support shorter prefixes before claiming that
compatibility.

The host selects a renderer from an explicit startup preference, validates the
entry point, ABI, required function-table prefix, and requested capabilities,
then creates the device. `RendererInstance::Create` tries the configured
preference first and falls back to the other plugin after load, negotiation, or
device-creation failure. Partial device state is destroyed before fallback;
both preferred and fallback results remain available in
`RendererLoadDiagnostics`.

## Path tracer entries (appended)

Eight entries follow `capture_screenshot` in the function table. A host may call
them only when the returned table size covers them and the plugin advertises
the matching capability bits:

| Entry | Capability | Purpose |
|---|---|---|
| `create_shape_mesh` | `CG_CAPABILITY_ANALYTIC_SHAPES` | A mesh handle for an analytic sphere, box, plane, or cylinder (`cg_shape_desc`). Instances transform it like any mesh. |
| `create_pbr_material` | `CG_CAPABILITY_PBR_MATERIALS` | A metallic-roughness material with transmission, IOR, specular, emission, and a procedural pattern (`cg_pbr_material_desc`). |
| `update_pbr_material` | `CG_CAPABILITY_PBR_MATERIALS` | Replaces a material's parameters in place; instances using it pick up the change. |
| `set_environment` | `CG_CAPABILITY_ENVIRONMENT` | Sun direction (unit vector towards the sun, renderer space), irradiance, and angular radius for the physical sky (`cg_environment_desc`). |
| `set_render_settings` | `CG_CAPABILITY_PROGRESSIVE` | Quality tier, bounce limit, exposure bias, and animation time (`cg_render_settings`). `quality` is `CG_QUALITY_LOW`..`CG_QUALITY_CINEMATIC` (a fixed tier) or the appended `CG_QUALITY_AUTO`: the renderer picks the tier for the GPU and remembers it per adapter (ADR 0036); renderers without it reject `CG_QUALITY_AUTO`. Appended fields: `navigation_lighting_scale` (glossy fraction while the camera moves, without a budget) and `frame_budget_ms`, the GPU frame-time budget: the renderer steers its render resolution every frame to hold it (a fixed tier down to 50%, never changing its features) and keeps light-probe updates to about a fifth of it; 0 renders at the tier's full resolution. |
| `get_frame_info` | `CG_CAPABILITY_PROGRESSIVE` | Frames submitted, frames accumulated on an unchanged view and scene, convergence, internal resolution, and GPU time (`cg_frame_info`). Hosts that pass the full struct also get GPU time by stage: visibility, lighting, denoise, and post; a host built against the shorter struct is still accepted. Hosts that pass the struct with the appended `quality_tier` also get the tier the frame was rendered at (what `CG_QUALITY_AUTO` chose, ADR 0036). |
| `query_frame_status` | `CG_CAPABILITY_FRAME_STATUS` | Never blocks: frames submitted, frames the GPU has finished, and whether `capture_screenshot` would return without waiting (`cg_frame_status`). |
| `capture_frame` | `CG_CAPABILITY_FRAME_CAPTURE` | Reads back frame `frame_index` (0 = the first the device submitted), waiting for it if needed. Only the last two submitted frames are resident; older ones, and frames dropped by a resize or quality change, return `CG_ERROR_INVALID_STATE`. Lets a host keep two frames in flight: submit n + 1, then read n. |

Shape dimensions are fixed: a sphere of radius 1, the box [-1, 1]^3, a plane
at local y = 0 with normal +Y (infinite, visible from above only), and a capped
cylinder of radius 1 around local Y with y in [-1, 1]. Scale through the
instance transform.

`CG_CAPABILITY_HEADLESS` means the device renders without a native window: the
host passes a null `native_window`, and `capture_screenshot` copies the most
recently submitted frame, waiting only for that frame. `CG_PIXEL_FORMAT_BGRA8_SRGB`
matches the 0xAARRGGBB words of a little-endian host; alpha is always opaque.
With `capture_frame`, submitting and reading back pipeline: a host reads frame
N while the GPU renders frame N + 1.

The Photon plugin renders in real time (ADR 0033): every frame is a finished
image, temporal histories are bounded to about half a second, and a moving view
looks like a still one. It reports `converged` once a still view has settled
(64 frames), when more frames would not change the image; a host may stop
submitting until something changes.

## Current implementation boundary

The implementation includes the public contract and C11 consumer test,
loadable software and D3D12 plugin products, host-side loading and capability
negotiation, and startup selection with fallback after plugin loading,
negotiation, or device creation. The D3D12 plugin presents through the borrowed
native window, submits scene geometry through the RHI, and supports resizing.
It does not advertise lighting, debug-line, or screenshot capabilities.

The Photon path tracer plugin (`cyber_photon_renderer`, built from
`plugins/photon_renderer_plugin.cpp` on the `cyber_photon` module) is headless
only: it rejects a native window with `CG_ERROR_UNSUPPORTED` and advertises
scene rendering, analytic shapes, PBR materials, environment, headless
read-back, and progressive refinement. It renders analytic shapes only and
rejects triangle meshes with `CG_ERROR_UNSUPPORTED`. Quality presets mirror the
Photon Live scalability table. GPU pipelines are cached in
`%LOCALAPPDATA%\Cyber Labs\Photon\pipelines.bin`, so only the first device
creation on a machine compiles them.

Runtime tests cover legacy function-table negotiation, the original software
device-descriptor prefix, software rendering and screenshots, preferred-plugin
failure and fallback, D3D12 error reporting, and a hidden-window D3D12 triangle
submission. The plugin host exposes renderer preference as a startup API; this
repository has no separate engine executable or persisted settings UI to wire.
