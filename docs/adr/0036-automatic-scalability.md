# 0036 — Automatic scalability

- **Status:** accepted
- **Date:** 2026-11-29
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0034 (deterministic per-frame renderer), ADR 0033 (dynamic
  resolution, superseded here for the plugin), [plugin ABI](../plugin-abi.md),
  Cyber Engine ADR 0013 (Auto viewport quality)

## Context

ADR 0034 gave the renderer `QualitySettings` (edge samples, probe density and
budget, material footprint, largest render resolution) but the plugin never
set them. Every preset rendered with the defaults and differed only in bounces
and resolution. `DynamicResolution` (ADR 0033) lowered the resolution to hold a
budget, but it could not change what a frame spends its time on. A slow GPU
sat at the 50% floor with the preset's full cost per pixel, and a fast GPU never
used its headroom.

Light-probe updates were also outside any budget. A tier's probe ray budget
(up to 524288 rays a frame at Cinematic) cost an Intel HD 530 about 30 ms a
frame whenever the light changed, which showed up as hitches.

Unreal's reference model: scalability groups with hardware benchmark
auto-detection (`sg.*`, `r.ScreenPercentage`), plus `r.DynamicRes` within the
chosen settings. The result is remembered in the user's settings.

## Decision

1. **`photon::Scalability`** (`scalability.h`) replaces `DynamicResolution` in
   the plugin. Five tiers (Low to Cinematic) each set the full `QualitySettings`,
   the glossy resolution and a range of render resolutions. Epic supersamples up
   to 125% and Cinematic up to 150%.
2. **Fixed tiers.** The host's `CG_QUALITY_LOW` to `CG_QUALITY_CINEMATIC` keep
   their features. Only the resolution follows the budget, down to 50%.
3. **`CG_QUALITY_AUTO`** (appended ABI value) also moves between tiers. It
   steps down when even a tier's lowest resolution misses the budget (6 frames
   during start-up, 20 after). It steps up when the next tier's highest
   resolution would fit with 15% to spare for 180 frames. It does not retry a
   tier it just left for 1800 frames.
4. **Remembered per adapter.** The chosen tier is written to
   `%LOCALAPPDATA%\Cyber Labs\Photon\scalability.txt`, keyed by vendor, device
   and adapter name, and the next run starts there. Only automatic mode writes
   it.
5. **Probe updates have their own budget.** Cost is measured per probe ray
   traced. Updates may take about a fifth of the budget, and beyond that
   `FrameDesc::probeShare` spreads the same updates over more frames. The light
   then takes longer to follow a change, but no frame misses its time. Pixels
   get what the probes leave.
6. **Reporting.** `cg_frame_info::quality_tier` (appended) reports the tier
   each frame was rendered at.
7. A tier change applies `SetQuality`/`SetMaxScale` before the next frame. It
   reallocates only when the largest render or glossy size or the probe budget
   changes. Timings of frames recorded at the previous tier are not fed to the
   new tier's cost model.

## Consequences

### Positive

- HD 530, 1170×800, 60 fps budget, Auto (settles on Low): **61.8 fps moving,
  worst frame 18 ms** once the tier is remembered. The first run on a new GPU
  has one ~45 ms hitch while it steps down.
- Fixed Cinematic on the same GPU: worst frame 65 → 30 ms (probe budget), 37 fps.
- Fast GPUs climb to Cinematic and supersample instead of idling.

### Negative

- A fixed Cinematic tier now really costs Cinematic (16 edge samples, full-res
  glossy, dense probes): 37 fps on an HD 530 instead of the 47 fps of the old
  default settings. Hosts that want frame rate first should use Auto.
- A tier change can stall for one frame while buffers are reallocated.
- With a reduced probe share, lighting follows a sun change more slowly.

## Alternatives considered

| Alternative | Why not |
|---|---|
| Keep `DynamicResolution` and only expose `QualitySettings` | Hosts would have to write their own tier logic; every host would get it differently. |
| A one-off benchmark at first launch | Costs a visible pause and measures a scene that is not the user's. The runtime controller measures the real scene and is remembered anyway. |
| Probe budget in milliseconds inside the renderer | The renderer has no frame budget; the controller already owns the budget split. |

## Follow-up

- Write ADR 0035 (presentation) for the window-present path in the plugin.
- On the HD 530, Low at 50% still spends about 5 ms on visibility and 6 ms on
  shading. These are the next targets for a crisper image on slow GPUs.
