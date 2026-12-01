# 21_photon_live — interactive path-traced scene

Photon's live viewer for Cyber Engine: a sunlit courtyard you can fly around
with Unreal Engine viewport controls, rendered in real time by a hybrid GPU
ray tracer on Direct3D 12. The engine owns and moves the objects
(`photon_scene.h` is the contract); Photon only renders them.

A built-in performance engine detects the hardware, measures it, picks the
best quality preset that holds the frame-rate target and then steers the
lighting resolution every frame to keep it there.

## Image samples

**Cyber Engine viewport:** the courtyard scene running inside the editor.

![Cyber Engine viewport showing the courtyard scene](images/cyber-engine-viewport.png)

**Renderer showcase:** an earlier project render featuring glossy materials,
reflections and indirect lighting.

![Renderer showcase with reflective spheres](../../docs/reports/images/phase-30-showcase.png)

**Material gallery:** a close look at the project's reflective material range.

![Reflective material gallery](../../docs/reports/images/phase-31-material-gallery.png)

## What is on screen

- Physically based materials: GGX metal and dielectric (clear-coat look),
  glass with Fresnel and refraction, rippling water, procedural marble, stone
  tiles with grout bevels and wet patches, wood, brushed copper, plaster,
  foliage.
- Sun light with ray-traced soft shadows (a real 0.5° disc), tinted through
  coloured glass.
- Sharp, noise-free reflections on chrome, mirrors, gold, black marble, car
  paint and water; clear refracting glass.
- Global illumination with next event estimation and multiple importance
  sampling; noise-free environment light from the sky.
- Emissive area lights (the floating orbs) moved by the "engine" every frame.
- Physically based sky (Rayleigh + Mie scattering with ozone) that follows the
  time of day (T / Y), with an anti-aliased sun disc.
- Optional light shafts through haze (G), depth of field with autofocus (B).
- Temporal anti-aliasing, denoising, bloom, auto exposure, ACES tone mapping,
  contrast-adaptive sharpening.

The test scene covers specific cases: the bench and roughness row (glossy to
matte), glass objects and a glass-laden café table (refraction), a mirror
ball and chrome pieces (reflections), a staircase and stacked crates (stepped
contact shadows, parallel edges), a swinging chrome pendulum under an arch
and a turning obelisk (moving shadows over still geometry), a fountain in the
reflecting pool, a statue, and planters with foliage.

## How a frame is made

Each kind of light gets the technique that suits it, the way production
engines split their work. Everything you look at directly (edges, textures,
sun shadows, reflections, glass, the sky) is computed per render pixel and
deterministically. Only diffuse indirect light, which is smooth by nature,
is path traced at a lower resolution and denoised.

| Pass | Resolution | What it does |
|---|---|---|
| visibility (`gbuffer.hlsl`) | render | Primary rays with **tile culling** (each 8x8 group gathers the objects its view cone touches, like a rasteriser's binning), materials with **filtered level of detail**, and **sun shadow rays**, also tile culled: the group gathers only the objects between its surface points and the sun. 12-byte G-buffer. |
| reflections (`reflect.hlsl`) | render | Glass and smooth objects trace their **reflection and refraction** deterministically, every pixel every frame at that frame's jitter, so the temporal upscaler resolves reflected edges as cleanly as direct ones. |
| shadow accumulation (`shadow.hlsl`) | render | Sun visibility gets its own reprojected history, clamped to the current neighbourhood: stable soft penumbrae, moving shadows followed at once. |
| lighting (`trace.hlsl`) | dynamic | Path-traced indirect light starting from the G-buffer surface, **demodulated** (diffuse divided by albedo, specular by the pre-integrated reflectance), accumulated in a reprojected history. Paths end at their first bounce in the **world-space radiance cache** (final gather). |
| radiance cache (`cache.hlsl`, `cache_update.hlsl`) | world space | Hash grid of cells (about 16 render pixels wide, by distance, per normal axis) that every lighting pixel feeds; the cells touched each frame fold their samples into a running mean, stale cells are evicted by a rolling sweep. |
| denoise (`filter.hlsl`) | dynamic | **History fix** (neighbourhood firefly rejection, a disc of neighbours with history, and the radiance cache for young pixels), 2–3 edge-aware à-trous passes, then one **wide pass for young pixels only**. |
| bloom (`bloom.hlsl`) | 1/8 | From the previous frame's image; also meters auto exposure. |
| composite (`taa.hlsl`) | render | Bilateral upsample of the lighting × render-resolution material, plus the sun (BSDF × visibility), traced reflections, emission and sky; motion vectors rebuilt from the G-buffer. |
| temporal upscale (`taa.hlsl`, `UPSCALE`) | screen | **Temporal super-resolution** (as Unreal's TSR, AMD's FSR 2): the history lives at screen resolution and accumulates the jittered render samples, then the grade. |
| present (`present.hlsl`) | screen | Adaptive sharpening, vignette, dither, statistics overlay. |

The render resolution is the swapchain size times the preset's **screen
percentage**; the temporal upscaler reconstructs the full screen resolution
from it. The lighting resolution is a dynamic fraction of the render
resolution.

### Temporal upscaling and anti-aliasing

The visibility pass jitters every frame (32 positions when upscaling, 16 at
100%). Each screen pixel takes this frame's estimate at its centre, bilinear
between the four nearest render samples (exact on smooth gradients, so
shading shows no bands however the jitter falls), and adds it to its
reprojected history with a weight that grows with how close the nearest
sample fell to the pixel centre, measured in screen pixels. Over the jitter
cycle the frames whose samples land right on a pixel dominate, so a still
image converges to the screen's resolution: distant walls stay in focus and
edges are anti-aliased at screen resolution instead of upscaled stair steps
(the old path anti-aliased at render resolution and then stretched the
image). The history (Catmull-Rom, depth-dilated motion) is clipped to the
3x3 colour box of the current samples; the box has a floor of a few percent
of the brightness, so the residual frame-to-frame lighting noise of flat
surfaces is averaged instead of passed through as flicker, and only a
history far outside the box (a disocclusion, a switched light) loses its
weight. A still pixel keeps some 70 frames' worth; motion lowers that so
nothing smears. Material detail is filtered to the screen pixel rather than
the render pixel (Unreal biases texture mips the same way under TSR).
Shading normals are bent back towards the eye where bump detail would tilt
them away, which used to leave a black, stair-stepped rim on curved
objects.

### Why it is stable and noise free

- **Sun shadows** are traced per render pixel towards a point of the sun disc
  that steps through a fixed 16-point pattern, interleaved across each 4x4
  pixel block. `shadow.hlsl` accumulates them with reprojection and clamps the
  history to the current 5x5 neighbourhood, so a still view converges to the
  exact soft penumbra and stops changing, while a moving shadow is followed
  immediately.
- **Reflections and glass** are traced deterministically. The hit is shaded
  with the sun (exact shadow ray), the emitters (analytic) and the
  environment (SH irradiance), so there are no random numbers and nothing to
  denoise. Glass traces both reflection and refraction (in through the front,
  out through the back) and blends them by the exact Fresnel term, instead of
  randomly choosing one per frame. Every pixel is traced every frame:
  reusing older samples, or interpolating a quarter or a checkerboard of
  them, left reflected edges jagged or blurred under the temporal upscaler.
- **Glossy reflections** (marble floor, polished wood, painted metal) have no
  random rays: one ray along the lobe's dominant direction, its hit shaded
  with the exact sun, the radiance cache and the environment, the sky
  blurred by roughness, and the emitters' glints added analytically
  (`GlossyRadiance` in `trace.hlsl`); rough surfaces take their average
  incoming light. The denoiser's specular filter supplies the lobe's blur.
  Random specular samples, whose history must stay short while the camera
  moves, made shiny floors crawl with speckles whenever you looked around.
- **Environment light** is projected onto spherical harmonics whenever the
  sun moves (sky above the horizon, sunlit ground below, sun disc excluded).
  The last vertex of every path uses it instead of one more random ray.
- **Indirect light history** is never shortened by camera motion. Diffuse
  light does not depend on the view, so reprojection carries it. History is
  capped per pixel: about 20 frames inside the sphere of influence of an
  object or light that moved this frame (`MovingSpheres`, sized from its
  bounds or its emitted power), rising smoothly to 1024 frames outside it.
  A moving sun caps it everywhere. (The cap used to be global: one animated
  object made every wall in view keep re-randomising.) Diffuse and specular
  keep separate lengths; only the specular history of smooth surfaces
  refreshes faster while the camera moves.
- **World-space radiance cache.** Diffuse light lives in world space as well
  as on screen, as in Lumen's radiance cache. Paths end at their first bounce
  in it (multi-bounce light with occlusion, almost no noise), trusting a
  cell with a probability that grows with its sample count so young cells
  never imprint blotches.
- **Disocclusion.** A revealed pixel starts from its cache cells' value as a
  history worth up to ten frames, in proportion to the samples behind it
  (looking back at an area you have seen is smooth at once). Young pixels
  also lean on the cache in the history fix, and a final wide à-trous pass
  acts only on them, so a newly seen area appears smooth and sharpens rather
  than appearing noisy and cleaning up. Young pixels also take more
  samples: 4 with no history of their own, 2 for the next few frames, then 1
  (they are a thin strip of the screen at any moment); the first bounce uses interleaved gradient noise
  (blue-noise-like), which the spatial filter removes far better than white
  noise. Haze is traced every frame for such pixels, so it shows no stripes.
- **Fireflies** are clamped against the history's mean plus four standard
  deviations before they can enter it. While a history is young, a pixel may
  not outshine its brightest same-surface neighbour, and a sun glint met
  through a rough bounce is dropped, so glossy floors do not sparkle in
  motion.
- **Screen edges:** lighting history is only taken from points that were on
  screen last frame, so the edge row is never smeared into revealed pixels.

### Detail that stays clean at any distance

Procedural materials receive the world-space size of the pixel footprint at
the hit, which is a ray cone: distance times pixel angle, stretched at grazing
angles. For reflections the cone widens by the mirror's curvature. Any
feature smaller than about one footprint (noise octaves, marble veins, grout
lines, wood grain, ripples, the tile pattern itself) fades to its average
instead of being point-sampled, the procedural equivalent of mip-mapping.
The noise is a tileable 64³ volume baked at start-up and read with one
hardware-filtered sample.

The same footprint also adds detail as you come closer, the procedural
equivalent of streaming in higher mips. Each fractal evaluates exactly the
octaves the footprint can resolve (computed up front, so far surfaces pay
nothing and the loop never diverges), and materials carry close-range
layers: hairline veins and crystal grain in marble, polish wear and faint
unevenness in the floor that breaks up reflections, sand speckle and
trowelled relief in plaster, fibres and pores in wood (whose grain follows
each face). Micro relief (`MicroBump`) tilts the shading normal only within a
few metres, where its finer octaves can show.

## Performance engine (`photon_perf.h/.cpp`)

1. **Hardware detection.** GPU name, vendor, dedicated and shared memory,
   integrated or discrete; CPU name and threads; system memory; display
   refresh rate. All printed at start-up.
2. **Calibration.** Over the first ~60 frames, GPU timestamps split the frame
   into a cost per million render pixels and a cost per million lighting
   pixels. That model predicts every preset, and the engine picks the highest
   one that meets the frame-rate target with 10% headroom. The result is
   cached per GPU and driver in `photon_live.ini`.
3. **Dynamic resolution.** Every few frames the lighting resolution moves
   toward the scale that lands the frame at 92% of the budget, within the
   preset's range, without ever reallocating.
4. **Scalability presets**, in the style of Unreal's scalability groups:

| Preset | Screen % | Lighting range | Bounces | Denoise passes |
|---|---|---|---|---|
| Low | 65 | 33–60% | 1 | 2 |
| Medium | 85 | 45–70% | 1 | 3 |
| High | 100 | 50–85% | 1 | 3 |
| Epic | 100 | 67–100% | 2 | 3 |
| Cinematic | 100 | 100% | 3 | 3 |

The frame-rate target defaults to 30 fps on integrated GPUs and 60 fps (or the
display refresh, if lower) on discrete ones.

### Overriding it

- Keys: **F4** quality (Auto → Low → … → Cinematic → Auto), **F5** target
  (30 / 45 / 60 / 90 / 120 / uncapped), **F6** dynamic resolution, **F3** a
  fixed lighting resolution, **F2** bounces.
- Command line: `--quality=auto|low|medium|high|epic|cinematic`,
  `--target-fps=N`, `--scale=P` (fixed lighting %), `--screen=P` (screen %),
  `--recalibrate`.
- `photon_live.ini` next to the executable is written on exit and can be
  edited. Delete its `[Calibration]` section to measure again.

## Build and run

Windows with a Direct3D 12 GPU. The shaders are compiled at build time with
the Windows SDK's `fxc.exe` and embedded in the executable.

```powershell
cmake --preset release
cmake --build --preset release --target cyber_sample_photon_live
.\build\release\samples\21_photon_live\cyber_sample_photon_live.exe
```

Other options: `--width=N --height=N` window size, `--bounces=N`, `--haze`,
`--demo` (slow orbit until you click), `--paused`, `--no-overlay`,
`--camera=x,y,z,yawDeg,pitchDeg`, `--frames=N`.

Testing tools:

- `--bench` flies a fixed 24-second camera path (orbit, a fast pull-back to
  a wide shot, a horizon sweep, a close pass) in fixed 1/60 s steps and
  prints the average and 1%-low frame times and the GPU time per pass.
- `--capture=file.bmp --capture-frame=N` renders N frames, saves the image
  and exits (input ignored). `--capture-count=K` saves K consecutive frames
  (`file_00.bmp`, …), which is how temporal stability (flicker) is measured.
- `PHOTON_TIMING=1` prints CPU time and per-pass GPU time once a second; the
  overlay (F1) shows the same live.

## Controls

| Input | Action |
|---|---|
| RMB + mouse | look around |
| RMB + W A S D, Q / E | fly, down / up (Shift faster) |
| RMB + wheel | fly speed |
| LMB drag | move forward / back and turn |
| MMB drag or LMB + RMB | pan |
| Wheel | dolly |
| Alt + LMB | orbit the point under the view centre |
| Alt + RMB / Alt + MMB | dolly / pan around the orbit point |
| F | focus the point under the view centre |
| Arrow keys | move |
| 1 2 3 4 | lit / albedo / normals / raw accumulation |
| T / Y | sun later / earlier |
| G, B, P | haze, depth of field, pause animation |
| F1 | statistics overlay |
| F2 / F3 | bounces / fixed lighting resolution |
| F4 / F5 / F6 | quality preset / frame-rate target / dynamic resolution |
| PageUp / PageDown | exposure |
| F11 / F12 / R / H / Esc | fullscreen / screenshot / reset camera / help / quit |

## Performance

Measured on an Intel HD Graphics 530 (i5-6400) at 1920x1017, Auto (Low), on
the full test scene (about 100 objects):

| Measurement | Result |
|---|---|
| `--bench` flight | 24.5 fps average, 17.6 fps 1% low |
| GPU per frame | visibility + reflections + shadow accumulation 15.3 ms, resolve 11.6 ms, lighting 7.4 ms, denoise 2.9 ms, present 2.9 ms, bloom 0.8 ms |
| Flicker, still camera, scene paused | 0.20% of pixels change by more than 6/255 between frames |
| Flicker, still camera, scene animating | 0.40% (mostly the moving orbs, pendulum and pool ripples) |

At 1280x720, Low, after the temporal upscaler and full-rate reflections: still
flicker 0.091% (scene paused) and 0.23% (animating), `--bench` 36.5 fps
average, 24.7 fps 1% low. Before them: 0.124% and 0.34%, 42.4 and 32 fps,
with a visibly softer image.

For comparison, the first version of this viewer (lighting traced at 40% and
temporally upscaled) ran at 64–67 ms per frame on the original, smaller
scene.

What keeps it fast:

- Coherent rays (primary, sun shadow) are tile culled instead of walking the
  BVH.
- Diffuse indirect light at a dynamic fraction of the resolution, demodulated
  so it upsamples without losing detail; dynamic resolution never
  reallocates.
- A 12-byte G-buffer, and motion vectors rebuilt rather than stored: on
  integrated GPUs, bytes written per pixel decide the cost of
  full-resolution passes.
- Deterministic reflections, SH ambient and accumulated shadows replace
  random rays that would need many frames to converge.
- A baked noise volume with hardware filtering; procedural detail filtered
  away where it would alias anyway.
- Two frames in flight, persistent command lists, a stackless object BVH for
  incoherent rays, shared-memory tiles in the denoiser and resolve.

## Files

| File | Role |
|---|---|
| `photon_scene.h/.cpp` | engine-facing scene: shapes, materials, transforms, sun; the test scene and its animation; CPU ray casts |
| `live_renderer.h/.cpp` | GPU resources, per-frame upload, object BVH build, pass recording, overlay font |
| `photon_perf.h/.cpp` | performance engine: hardware detection, calibration, presets, dynamic resolution, `photon_live.ini` |
| `photon_camera.h/.cpp` | Unreal-style camera controller |
| `photon_sky.h/.cpp` | atmosphere integration into the sky table |
| `shaders/common.hlsl` | constants, packing, G-buffer layout, SH ambient, sun BSDF |
| `shaders/scene.hlsl` | intersection, BVH, sky, procedural materials with level of detail, BSDF, light sampling, mirror and glass shading |
| `shaders/gbuffer.hlsl` | visibility, materials, tile-culled sun shadows |
| `shaders/reflect.hlsl` | traced reflections and refraction |
| `shaders/shadow.hlsl` | temporal accumulation of sun visibility |
| `shaders/trace.hlsl` | path-traced indirect light and its temporal accumulation |
| `shaders/filter.hlsl` | history fix and à-trous denoiser |
| `shaders/bloom.hlsl` | bloom and auto exposure |
| `shaders/taa.hlsl` | composite (lighting upsample, materials, sun, reflections) and temporal upscale with the grade |
| `shaders/present.hlsl` | sharpening, vignette, dither, overlay |

## Limits

- Direct3D 12 only: the Vulkan backend's built-in HLSL translator does not
  cover these shaders yet.
- Shapes are analytic (sphere, box, plane, cylinder). Triangle meshes need a
  per-mesh BLAS under the object BVH; the CPU `raytrace.h` builder is the
  natural source for it.
- At most 256 objects (the G-buffer stores the object index in 8 bits).
- The ground plane is one-sided (as a landscape is in Unreal): flown under
  the map, the camera sees the scene and sky through it.
- On the Intel HD 530 the Low preset does not yet hold 30 fps on the full
  test scene at 1080p.
- Depth of field is stochastic (a new lens sample each frame, resolved by the
  temporal anti-aliasing), so it is noisy while the camera moves.
