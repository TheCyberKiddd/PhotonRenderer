# 0033 — Real-time frame model, dynamic resolution, and pipelined read-back

- **Status:** accepted
- **Date:** 2026-11-24
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0031 (path tracer plugin), ADR 0032 (frame status),
  [plugin ABI](../plugin-abi.md), Cyber Engine ADR 0011 (real-time viewport)

## Context

Photon behaved like an offline progressive renderer inside a game engine:

- The lighting history grew to **1024 frames** where nothing moved, the
  radiance cache kept 1024 samples, and the denoiser switched itself off once a
  history passed 256 frames. A view kept refining for seconds after the
  camera stopped (minutes at low frame rates), so a moving view and a still
  one looked different. Hosts reported "converged" only after 96 frames.
- The temporal upscaler cut its anti-aliasing history to **4** splat weights
  under fast motion and tightened its clip box to the bare min/max: edges
  stair-stepped exactly while the camera moved.
- Every frame rendered at the preset's full resolution whatever the GPU.
  Cinematic at 1170×800 on an Intel HD Graphics 530 took **170 ms** (5.5 fps).
- Changing the screen percentage reallocated every render-resolution buffer
  behind a GPU wait, so it could not follow the frame rate.
- Hosts read frames back one at a time (submit, wait, read), so the GPU idled
  while the host copied and recorded.

Unreal Engine's model is the reference: every frame is a finished image;
temporal accumulation is short and bounded (TAA/TSR histories of roughly a
dozen to a few dozen frames, Lumen's screen probes and NVIDIA's NRD of about
30, NRD 4.18 bounded in time rather than frames); dynamic resolution
(`r.DynamicRes.FrameTimeBudget`, default 33.3 ms, `MinScreenPercentage` 50,
`TargetedGPUHeadRoom`) trades render resolution for frame time while TSR
reconstructs the output; the render thread runs a frame ahead of the GPU.

## Decision

1. **Bounded, time-based lighting history.** The history window is
   `kLightingHistorySeconds` = 0.5 s of frames at the smoothed frame rate,
   clamped to 8–32 frames (`Jitter.w`). Gaps of 0.25 s or more (a host idle on
   a settled view) do not count as frame intervals. The denoiser's
   "young history" threshold scales with the window, so it keeps working at
   steady state (strength `3/sqrt(len)`, 0.53 at 32 frames, 1 at 8).
2. **Smooth reflections have the same memory moving or still** (1/5 for
   mirrors up to the diffuse rate for rough surfaces), so stopping the camera
   no longer sharpens them.
3. **Radiance cache memory 256 samples** (was 1024). It feeds only bounces
   after the first surface; the prior and blend thresholds that assumed 1024
   are rescaled to 256.
4. **Anti-aliasing keeps its history in motion.** The splat-weight cap goes
   from 48 (still) to 20 (fast, ≥ 16 px/frame) instead of 4, and the variance
   clip's gamma from 2.75 to 1.5 instead of 1.0. Stale colour is still
   rejected by the clip and the weight cut for hard clips.
5. **`Settled()`** (`kSettledFrames` = 64: the lighting window plus the
   jitter cycles) replaces the 96-frame "converged" threshold. Hosts may stop
   rendering a settled view.
6. **Dynamic resolution without reallocation.** Render-resolution buffers are
   allocated for 100% of the output and lighting buffers for the largest
   lighting scale at 100%; `FrameDesc::screenScale` picks this frame's screen
   percentage (0.5–1) and every pass indexes with the current width. A width
   change steps the frame counter by 4 (even, so history parity holds) so
   per-pixel reflection reuse never reads another pixel's slot.
   `SetScreenScale` no longer stalls.
7. **`DynamicResolution` controller** (`dynamic_resolution.h`): a two-term
   cost model (render-resolution ms/pixel, lighting ms/pixel) fitted from GPU
   timestamps, one factor `s` driving screen percentage `maxScreen·s` (floor
   50%) and lighting fraction `maxLighting·s` (floor 35%), solved by
   bisection for the budget minus 10% headroom. Down at once when over
   budget, up by a fifth of the way past a 3% dead band, quantized to 1/128.
   The quality preset's bounces, denoiser and effects never change.
8. **ABI additions** (appended, gated): `cg_render_settings::frame_budget_ms`
   (0 = fixed full resolution); `capture_frame(device, frame_index, image)`
   with `CG_CAPABILITY_FRAME_CAPTURE`, reading either of the last two
   submitted frames, so a host keeps two frames in flight.
9. **Contrast-adaptive sharpening follows the upscale ratio**: up to 1.8× at
   50% screen percentage.

## Consequences

### Positive

- Cinematic, 1170×800, HD 530, 60 fps target: **20.6 ms GPU, 45.6 fps**
  moving (was 170 ms, 5.5 fps): 8.3× faster with the same features, render
  resolution at the 50% floor. A 30 fps target settles at 28 ms with a higher
  lighting resolution. GPUs with headroom climb back to the preset's full
  resolution automatically, so one preset serves every PC.
- A moving frame looks like a still one: no visible refinement, anti-aliased
  edges while navigating, and a still view settles within half a second.
- Host CPU per frame: 0.3 ms recording; read-back overlaps the next frame.

### Negative

- Render-resolution buffers are always allocated at 100% (60 bytes per render pixel; at 50% that is
  about 45 bytes per output pixel more than before).
- A still view's diffuse lighting averages at most 32 frames instead of up to
  1024: slightly more residual noise in a still image, now carried by the
  denoiser and the anti-aliasing history instead.
- Frames reach the host one frame later when two are in flight.

### Neutral

- `navigation_lighting_scale` still works for hosts that do not set a frame
  budget.

## Alternatives considered

| Alternative | Why not |
|---|---|
| Keep progressive refinement, add a "game mode" | Two behaviours to maintain and test; the editor must show what the game shows. |
| Lower bounces or drop effects under load | Changes what the scene looks like; Unreal trades resolution first and so do we. |
| Frame-count history (fixed 32) | Converges in 5 s at 6 fps; time-bounded windows give the same half second everywhere (NRD 4.18). |
| Reallocate on screen percentage changes with a minimum period (as `r.DynamicRes.MinResolutionChangePeriod`) | Allocating for the maximum makes every change free; the period exists in Unreal because its targets are reallocated or aliased per change. |
| Read the newest finished frame instead of a numbered one | Ambiguous for the host; a frame index is deterministic and testable. |

## Follow-up

- Visibility (7.7 ms) and the output-resolution passes (TSR + present,
  ~8.5 ms) are the floor at 50%: tile the visibility pass's shadow and
  reflection work, and move bloom to the render resolution.
- GPU-tier calibration on first run so the first frames start near the right
  factor instead of at 100%.
