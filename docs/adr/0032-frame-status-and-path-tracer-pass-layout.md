# 0032 — Non-blocking frame status, per-stage timings, and a lighter path-tracing frame

- **Status:** accepted
- **Date:** 2026-11-24
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0031 (path tracer plugin), [plugin ABI](../plugin-abi.md),
  Cyber Engine ADR 0009 (viewport render thread)

## Context

Cyber Engine's editor drives the path tracer through the headless plugin. Two
problems showed up at the Cinematic preset (full lighting resolution, three
bounces) on an Intel HD Graphics 530:

- `capture_screenshot` waits for the frame. A host could not ask whether a frame
  was finished without blocking, so the editor's UI thread stalled on the GPU
  every tick.
- A frame at 1170×800 took 243 ms of GPU time. Per-dispatch timestamps showed
  where: path tracing 121 ms, the denoiser 72–80 ms (its wide pass alone
  24–28 ms), visibility 12 ms, sun shadows 10 ms, composite 9 ms.

The quality of the image is the product. Optimizations may not change the
result.

## Decision

1. **`query_frame_status`** (appended entry, `CG_CAPABILITY_FRAME_STATUS`)
   reports frames submitted, frames the GPU finished, and whether
   `capture_screenshot` would return at once. It never blocks. Frame n signals
   fence value n + 1, so the fence's completed value is the finished count.
2. **`cg_frame_info` gains GPU time by stage** (visibility, lighting, denoise,
   post) as appended fields. The plugin writes them only when the caller's
   `size` covers them and still accepts the shorter struct.
3. **À-trous passes work on lattices.** A pass with step s reads nine taps s
   pixels apart. Each 8×8 group now takes pixels spaced s apart (one of s×s
   phases), so its taps are neighbours on that lattice and the group loads a
   10×10 shared tile whatever the step. The old contiguous tile of
   (8 + 2s)² texels loaded up to nine times what it used at step 8 and, at 24²
   float4 × 3, limited occupancy. The wide pass also skips the tile entirely in
   groups without a young pixel. The taps, weights, and order of summation are
   unchanged.
4. **The history fix tiles its 3×3 firefly check.** Each group loads geometry
   and the two luminances of its pixels and a one-pixel border into shared
   memory once (100 loads instead of 512 per group, two floats instead of two
   colours).
5. **The first surface's glossy reflection is its own pass** (`glossy.hlsl`),
   dispatched just before the lighting pass, which reads the result (float32,
   so nothing is rounded). The function and its inputs are unchanged. Inlined,
   it made the lighting kernel so large that path tracing and the glossy ray
   together cost 120 ms where each alone cost 80 and 25.
6. **The lighting kernel runs in 16×4 thread groups** instead of 8×8. On the
   HD 530 the large kernel schedules better in wider, shorter groups (lighting
   97 → 86 ms, repeated runs). The lighter render-resolution passes showed no
   gain and stay 8×8; the visibility pass culls per 8×8 tile.

## Consequences

### Positive

- Cinematic at 1170×800 on the HD 530: **243 → 148–151 ms** per frame (−39%).
  Denoise 72–80 → 34 ms (history fix 16.8 → 7.7, à-trous 10–13 → 7 each, wide
  28 → 6). Lighting 120 → 86 ms (glossy pass, then 16×4 groups).
- The image is unchanged: the same samples, taps, weights, and arithmetic.
- Hosts can read back only finished frames and show where GPU time goes.

### Negative

- One more pass and one more lighting-resolution buffer (12 bytes per pixel).
- Lattice dispatches round each phase up to whole groups: up to s − 1 more
  group columns per pass, idle threads at the edges.

### Neutral

- `capture_screenshot` keeps its semantics; old hosts see no change.

## Alternatives considered

| Alternative | Why not |
|---|---|
| Lower bounces or lighting resolution at Cinematic | Changes the image, which is the point of the preset. |
| Skip the wide denoise pass once the image is still | Saves the same time only when still, and relies on the CPU guessing every pixel's history length. The per-group skip is exact. |
| Amortize the glossy ray over frames | Halves the samples its anti-aliasing averages; slower convergence of reflected edges. |
| Wavefront path tracing (separate ray and shade passes) | The next step for the remaining 90 ms, but a larger restructuring; deferred. |

## Follow-up

- Split the lighting kernel further (history reprojection, path segments) and
  measure occupancy per pass.
- Tile the render-resolution passes the same way (visibility 11 ms, sun shadow
  accumulation 10 ms, composite 9 ms).
- Shader dependency tracking: a change to an included `.hlsl` (scene, cache)
  does not yet rebuild the shaders that include it.
