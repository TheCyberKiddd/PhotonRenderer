# 21_photon_live — interactive real-time renderer

Photon's live viewer for Cyber Engine: a sunlit courtyard you can fly around
with Unreal Engine viewport controls, rendered in real time by a hybrid GPU
ray tracer on Direct3D 12. The sample owns and moves the objects; Photon only
renders them.

A built-in performance engine detects the hardware, measures it, picks the
best quality preset for the frame-rate target and adjusts glossy-reflection
resolution to help hold it.

## Image samples

**Cyber Engine viewport:** the courtyard scene running inside the editor.

![Cyber Engine viewport showing the courtyard scene](images/cyber-engine-viewport.png)

**Renderer showcase:** an earlier project render featuring glossy materials,
reflections and indirect lighting.

![Renderer showcase with reflective spheres](../../docs/reports/images/phase-30-showcase.png)

**Material gallery:** a close look at the project's reflective material range.

![Reflective material gallery](../../docs/reports/images/phase-31-material-gallery.png)

## What is on screen

- Physically based materials: GGX metal and dielectric, glass with Fresnel
  and refraction, rippling water, procedural marble, stone tiles with grout
  bevels and wet patches, wood, brushed copper, plaster and foliage.
- Analytic soft sun visibility and contact occlusion, with coloured shadows
  through glass.
- Traced mirror and glass reflections, plus filtered glossy reflections on
  chrome, gold, black marble, car paint and water.
- Diffuse global illumination from a world-space irradiance-probe volume,
  with multiple light bounces.
- Emissive area lights (the floating orbs) moved by the sample every frame.
- Physically based sky (Rayleigh and Mie scattering with ozone) that follows
  the time of day (T / Y), with an anti-aliased sun disc.
- Optional haze (G), temporal super-resolution, bloom, auto exposure, filmic
  tone mapping and sharpening. Depth of field is reserved and not rendered.

The test scene covers the bench and roughness row (glossy to matte), glass
objects and a glass-laden cafe table, a mirror ball and chrome pieces, a
staircase and stacked crates, a swinging chrome pendulum under an arch, a
turning obelisk, a fountain in the reflecting pool, a statue, and planters
with foliage.

## How a frame is made

Surface visibility, direct lighting and reflections are computed for the
current frame. Diffuse indirect light is gathered into world-space probes;
temporal history is used for anti-aliasing and upscaling, not to accumulate
per-pixel lighting.

| Pass | Resolution | What it does |
|---|---|---|
| probes (`probe_trace.hlsl`, `probe_blend.hlsl`) | world space | Trace and blend irradiance and distance probes when the scene or lighting changes; the per-frame ray budget can spread updates across frames. |
| visibility (`gbuffer.hlsl`) | render | Primary rays, tile culling, filtered procedural materials and a compact G-buffer. |
| light visibility (`lightvis.hlsl`) | render | Analytic soft sun shadows and contact occlusion. |
| reflections (`reflect.hlsl`) | render | Trace mirror and glass reflection/refraction. |
| glossy reflections (`glossy.hlsl`, `glossy_filter.hlsl`) | glossy | Trace one ray along each glossy lobe's dominant direction, then apply an edge-aware filter. |
| shading (`shade.hlsl`) | render | Combine probe GI, sun visibility, reflections, emission, sky and fog. |
| anti-aliasing (`tsr.hlsl` or `edge.hlsl`) | screen or render | Temporal super-resolution by default; disabling it uses per-edge sub-pixel geometry samples. |
| bloom (`bloom.hlsl`) | 1/8 | Bloom and auto exposure from the current frame. |
| present (`present.hlsl`) | screen | Tone mapping, sharpening, vignette, dither and statistics overlay. |

Render resolution follows the preset's screen percentage. Glossy-reflection
resolution is adjusted separately to meet the frame-time target.

### Temporal upscaling and anti-aliasing

With temporal upscaling enabled (the default), primary rays use a 16-phase
Halton jitter. `tsr.hlsl` reprojects screen-resolution history using camera
and per-object motion, checks that history belongs to the same surface, and
clips it to the current neighbourhood before reconstructing and sharpening
the image. This history is for anti-aliasing and upscaling; lighting is
computed for the current frame.

With temporal upscaling disabled, `edge.hlsl` traces 4, 8 or 16 sub-pixel
geometry rays at detected edges. Probe updates can continue briefly after a
lighting or scene change, then freeze when the view settles.

### Lighting and stability

- **Diffuse global illumination** uses a world-space volume of octahedral
  irradiance and distance probes. Probe rays update when the scene or lighting
  changes; the renderer's per-frame ray budget can spread updates across
  frames.
- **Sun shadows and contact occlusion** are analytic (`lightvis.hlsl`), not
  temporal ray-traced histories.
- **Mirror and glass reflections** are traced at render resolution.
  **Glossy reflections** use one ray along the lobe's dominant direction and
  an edge-aware filter; they do not use the removed path-tracing denoiser.
- **Temporal history** belongs to TSR only. It is reprojected and rejected
  around disocclusions to reduce ghosting while preserving detail in motion.

### Detail that stays clean at any distance

Procedural materials receive the world-space size of the pixel footprint at
the hit, which is a ray cone: distance times pixel angle, stretched at grazing
angles. For reflections the cone widens by the mirror's curvature. Any
feature smaller than about one footprint (noise octaves, marble veins, grout
lines, wood grain, ripples, the tile pattern itself) fades to its average
instead of being point-sampled, the procedural equivalent of mip-mapping.
The noise is a tileable 64³ volume baked at start-up and read with one
hardware-filtered sample.

The same footprint adds detail as you come closer, the procedural equivalent
of streaming in higher mips. Each fractal evaluates exactly the octaves the
footprint can resolve, and materials carry close-range layers: hairline veins
and crystal grain in marble, polish wear in the floor, sand speckle and
trowelled relief in plaster, fibres and pores in wood. Micro relief
(`MicroBump`) tilts the shading normal only within a few metres, where its
finer octaves can show.

## Performance engine (`photon_perf.h/.cpp`)

1. **Hardware detection.** GPU name, vendor, dedicated and shared memory,
   integrated or discrete; CPU name and threads; system memory; display
   refresh rate. All printed at start-up.
2. **Calibration.** After a warm-up, GPU timestamps from 40 frames estimate
   render-pixel and lighting-pixel costs. The model picks the highest preset
   expected to meet the frame-rate target with 10% headroom. Calibration is
   cached per GPU and driver in `photon_live.ini`.
3. **Dynamic resolution.** Every four frames the glossy-reflection resolution
   moves toward the scale that targets 92% of the frame-time budget, within
   the preset's range. It does not reallocate buffers.
4. **Scalability presets**, in the style of Unreal's scalability groups:

| Preset | Screen % | Glossy range | Bounces | Glossy filter passes |
|---|---|---|---|---|
| Low | 65 | 33–60% | 1 | 2 |
| Medium | 85 | 45–70% | 1 | 3 |
| High | 100 | 50–85% | 1 | 3 |
| Epic | 100 | 67–100% | 2 | 3 |
| Cinematic | 100 | 100% | 3 | 3 |

The frame-rate target defaults to 30 fps on integrated GPUs and 60 fps (or
the display refresh, if lower) on discrete ones.

### Overriding it

- Keys: **F4** quality (Auto → Low → … → Cinematic → Auto), **F5** target
  (30 / 45 / 60 / 90 / 120 / uncapped), **F6** dynamic resolution, **F3** a
  fixed glossy-reflection resolution, **F2** bounces.
- Command line: `--quality=auto|low|medium|high|epic|cinematic`,
  `--target-fps=N`, `--scale=P` (fixed glossy %), `--screen=P` (screen %),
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

- `--bench` flies a fixed 24-second camera path in fixed 1/60 s steps and
  prints average and 1%-low frame times and GPU timings by stage.
- `--capture=file.bmp --capture-frame=N` renders N frames, saves the image
  and exits. `--capture-count=K` saves K consecutive images (`file_00.bmp`,
  …) for visual comparison.
- `PHOTON_TIMING=1` prints CPU time and GPU timings by stage once a second; the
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
| 1 2 3 4 | lit / albedo / normals / raw lighting debug view |
| T / Y | sun later / earlier |
| G / P | haze / pause animation |
| B | depth of field toggle (reserved; currently has no render effect) |
| F1 | statistics overlay |
| F2 / F3 | bounces / fixed glossy-reflection resolution |
| F4 / F5 / F6 | quality preset / frame-rate target / dynamic resolution |
| PageUp / PageDown | exposure |
| F11 / F12 / R / H / Esc | fullscreen / screenshot / reset camera / help / quit |

## Performance

Reference measurement on an Intel HD Graphics 530 (i5-6400), at 1170x800 in
Auto: 17.6 ms GPU time while moving. Results vary with the scene, driver and
quality settings.

The renderer stays responsive through tile-culled visibility work, filtered
procedural detail, probe updates spread across frames, independently scaled
glossy reflections, and temporal reconstruction at reduced render
resolutions. It keeps two frames in flight and uses a stackless object BVH for
incoherent rays.

## Files

| File | Role |
|---|---|
| `samples/21_photon_live/main.cpp` | sample entry point, scene setup, animation and controls |
| `engines/cyber_photon/include/cyber/photon/scene.h` and `engines/cyber_photon/src/scene.cpp` | scene API, showcase scene and animation |
| `engines/cyber_photon/include/cyber/photon/live_renderer.h` and `engines/cyber_photon/src/live_renderer.cpp` | GPU resources, frame recording and render passes |
| `samples/21_photon_live/photon_perf.h/.cpp` | hardware detection, calibration, presets and resolution control |
| `samples/21_photon_live/photon_camera.h/.cpp` | camera controller |
| `engines/cyber_photon/src/sky.cpp` | atmosphere integration |
| `engines/cyber_photon/shaders/scene.hlsl` | intersections, BVH, sky, procedural materials and BSDF |
| `engines/cyber_photon/shaders/probe_trace.hlsl`, `probe_blend.hlsl` | irradiance-probe GI |
| `engines/cyber_photon/shaders/gbuffer.hlsl`, `lightvis.hlsl` | visibility, materials and analytic sun visibility |
| `engines/cyber_photon/shaders/reflect.hlsl`, `glossy.hlsl`, `glossy_filter.hlsl` | mirror, glass and glossy reflections |
| `engines/cyber_photon/shaders/shade.hlsl`, `edge.hlsl`, `tsr.hlsl` | shading, edge AA and temporal upscaling |
| `engines/cyber_photon/shaders/bloom.hlsl`, `present.hlsl` | bloom, exposure and presentation |

## Limits

- Direct3D 12 only: the Vulkan backend's built-in HLSL translator does not
  cover this module's complete shader set yet.
- Shapes are analytic (sphere, box, plane, cylinder). Triangle meshes need a
  per-mesh BLAS under the object BVH.
- At most 256 objects (the G-buffer stores the object index in 8 bits).
- The ground plane is one-sided; flown under the map, the camera sees the
  scene and sky through it.
- Depth of field is reserved and currently has no render effect.
