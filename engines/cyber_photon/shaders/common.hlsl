// Photon -- shared declarations for every pass.
//
// The scene is a flat list of analytic objects (sphere, box, plane, cylinder),
// each with an affine transform and a physically based material. Rays are
// intersected in object space, so non-uniform scale and rotation are free.
//
// Every frame is a complete image of its own (ADR 0034): primary rays go
// through pixel centres, all lighting is evaluated deterministically, edges are
// anti-aliased inside the frame, and the only state carried between frames
// lives in world space (the irradiance probes) or is the eye's adaptation
// (exposure). Two sizes are in play:
//   render  the resolution the scene is rendered at (the screen size, or a
//           fraction or multiple of it chosen by the scalability controller)
//   screen  the output (swapchain) size

#define PI 3.14159265358979
#define TWO_PI 6.28318530717959
#define INV_PI 0.318309886183791
#define RAY_EPS 1.0e-3
#define FAR_T 1.0e30

#define SHAPE_SPHERE 0
#define SHAPE_BOX 1
#define SHAPE_PLANE 2
#define SHAPE_CYLINDER 3

#define PATTERN_NONE 0
#define PATTERN_TILES 1
#define PATTERN_PLASTER 2
#define PATTERN_MARBLE 3
#define PATTERN_WATER 4
#define PATTERN_WOOD 5
#define PATTERN_BRUSHED 6
#define PATTERN_GRID 7

#define OBJ_FLAG_NO_SHADOW 1u
#define OBJ_FLAG_SELECTED 2u        // editor selection outline (ADR 0042)
#define OBJ_FLAG_ACTIVE 4u

#define FLAG_FOG 1u
#define FLAG_ANIMATED 4u
#define FLAG_RESET 8u
#define FLAG_FIRST_FRAME 16u
#define FLAG_CAMERA_MOVED 32u
#define FLAG_PROBES_RESET 64u
#define FLAG_TEMPORAL 128u        // temporal super resolution (tsr.hlsl) replaces the edge pass
#define FLAG_HISTORY_RESET 256u   // the temporal history is invalid this frame

#define NO_OBJECT 0xFFu

cbuffer Frame : register(b1, space0)
{
    float4 CamPosTime;      // xyz eye, w scene time in seconds
    float4 CamRight;        // xyz right, w tan(half horizontal fov)
    float4 CamUp;           // xyz up, w tan(half vertical fov)
    float4 CamFwd;          // xyz forward, w unused
    float4 SunDir;          // xyz towards the sun, w cos(angular radius)
    float4 SunRadiance;     // rgb sun disc radiance, w sky intensity scale
    float4 Render;          // render width, height, 1/width, 1/height
    float4 Screen;          // screen width, height, 1/width, 1/height
    float4 GlossySize;      // glossy reflection width, height, 1/width, 1/height
    float4 Footprint;       // x radians per render pixel, y material footprint scale, z tan(sun angular radius), w contact occlusion range (m)
    uint4 Counts;           // objects, lights, frame index, flags
    uint4 Settings;         // light bounces, sky table width, sky table height, debug view
    uint4 Bvh;              // unbounded objects, BVH nodes, edge sub-samples, edge list capacity
    float4 Fog;             // density, height falloff, phase asymmetry, unused
    float4 Post;            // exposure compensation (EV), bloom strength, sharpening, vignette
    float4 Timing;          // frame interval (s), adaptation speed, zw sub-pixel jitter (render pixels)
    uint4 Quality;          // x glossy filter passes, y overlay lines, z overlay width (chars), w unused
    float4 ProbeOrigin;     // xyz position of probe (0, 0, 0), w longest probe ray (m)
    float4 ProbeSpacing;    // xyz distance between probes, w surface bias along the normal (m)
    uint4 ProbeCounts;      // probes along x, y, z, total
    uint4 ProbeLayout;      // rays per probe update, probes per atlas row, unused, unused
    float4 ProbeParams;     // x surface bias towards the eye (m), y, z, w unused
    float4 ProbeAtlas;      // irradiance atlas width, height, distance atlas width, height
    float4 AmbientSh[9];    // environment irradiance, SH bands 0-2, cosine-convolved (rgb)
    float4 PrevCamPos;      // the previous frame's camera, for temporal reprojection
    float4 PrevCamRight;    // xyz right, w tan(half horizontal fov)
    float4 PrevCamUp;       // xyz up, w tan(half vertical fov)
    float4 PrevCamFwd;
    float4 OutlineSelected; // rgb selected outline (sRGB), w outline width in screen pixels (ADR 0042)
    float4 OutlineActive;   // rgb active outline (sRGB), w opacity of debug lines behind geometry
    uint4 Lines;            // x debug line count, y line width in screen pixels, z any selection, w selected objects listed
    uint4 SelectedIds[8];   // the selected objects' indices, up to 32 (selection.hlsl)
};

// This frame's sub-pixel offset of every primary ray, in render pixels.
#define Jitter (Timing.zw)

struct Object
{
    float4 inv0;           // world -> local rows
    float4 inv1;
    float4 inv2;
    float4 prev0;          // previous frame local -> world rows
    float4 prev1;
    float4 prev2;
    float4 bound;          // world bounding sphere (radius < 0: unbounded)
    float4 shape;          // x shape, y flags, z,w unused
    float4 baseRough;      // base colour, roughness
    float4 emitMetal;      // emitted radiance, metallic
    float4 mat;            // transmission, ior, pattern, pattern scale
    float4 pattern;        // secondary colour, clearcoat-ish specular boost
};

struct Light
{
    float4 posRadius;      // world centre, radius
    float4 emission;       // radiance, object index
};

float Luma(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float Sq(float x)
{
    return x * x;
}

float MaxOf(float3 v)
{
    return max(v.x, max(v.y, v.z));
}

// --------------------------------------------------------------------------
// Hashing (the dither and the probes' ray rotation; nothing per pixel is
// random any more).
// --------------------------------------------------------------------------

uint Pcg(uint v)
{
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

// --------------------------------------------------------------------------
// Packing helpers.
// --------------------------------------------------------------------------

uint PackHalf2(float a, float b)
{
    return f32tof16(a) | (f32tof16(b) << 16);
}

float2 UnpackHalf2(uint v)
{
    return float2(f16tof32(v & 0xFFFFu), f16tof32(v >> 16));
}

// Octahedral unit-vector encoding, 16 bits per axis: about 0.003 degrees of
// error, plenty for mirror reflections.
float2 OctWrap(float2 v)
{
    return (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
}

uint PackNormal(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 e = n.z >= 0.0 ? n.xy : OctWrap(n.xy);
    uint2 q = (uint2)round(saturate(e * 0.5 + 0.5) * 65535.0);
    return q.x | (q.y << 16);
}

float3 UnpackNormal(uint v)
{
    float2 e = float2(v & 0xFFFFu, v >> 16) * (2.0 / 65535.0) - 1.0;
    float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
    float t = saturate(-n.z);
    n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
    return normalize(n);
}

// Albedo in 8 bits per channel with a square-root curve (close to sRGB), so
// dark materials such as black marble keep their precision; roughness in the
// top byte.
uint PackAlbedoRough(float3 albedo, float rough)
{
    uint3 a = (uint3)round(sqrt(saturate(albedo)) * 255.0);
    uint r = (uint)round(saturate(rough) * 255.0);
    return a.r | (a.g << 8) | (a.b << 16) | (r << 24);
}

float3 UnpackAlbedo(uint v)
{
    float3 a = float3(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu) * (1.0 / 255.0);
    return a * a;
}

float UnpackRough(uint v)
{
    return (float)(v >> 24) * (1.0 / 255.0);
}

void Basis(float3 n, out float3 t, out float3 b)
{
    float s = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (s + n.z);
    float c = n.x * n.y * a;
    t = float3(1.0 + s * n.x * n.x * a, s * c, -s * n.x);
    b = float3(c, s + n.y * n.y * a, -n.y);
}

// The primary ray through render pixel position `pos` (pixel units; a pixel's
// centre is at +0.5).
// The primary ray through render-space position `pos` (pixel centres at
// .5), offset by this frame's jitter (zero without temporal upscaling).
float3 RenderRayDir(float2 pos)
{
    float2 ndc = (pos + Jitter) * Render.zw * 2.0 - 1.0;
    return normalize(CamFwd.xyz + CamRight.xyz * (ndc.x * CamRight.w) - CamUp.xyz * (ndc.y * CamUp.w));
}

// True when no component is NaN or infinite. Tests the exponent bits, because
// the compiler may assume floats are finite and fold isnan() away.
bool IsFinite3(float3 v)
{
    uint3 bits = asuint(v) & 0x7F800000u;
    return all(bits != 0x7F800000u);
}

// Pre-integrated specular reflectance (Karis' analytic fit of the split-sum
// environment BRDF).
float3 EnvBrdfApprox(float3 f0, float NoV, float rough)
{
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
    float4 r = rough * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
    return f0 * ab.x + ab.y;
}

// --------------------------------------------------------------------------
// The G-buffer: one uint3 (12 bytes) per render pixel.
//   x  view depth along the camera axis: the top 24 bits of the float (15 bits
//      of mantissa, 3e-5 relative precision) | object index in the low 8 bits;
//      negative for the sky
//   y  shading normal (octahedral 16:16); sky: radiance r,g (half)
//   z  albedo (sqrt 8:8:8) and roughness (8); sky: radiance b (half)
// --------------------------------------------------------------------------

struct GSample
{
    bool hit;
    float depth;
    float3 normal;
    float3 albedo;
    float rough;
    uint obj;
    float3 sky;
};

uint3 PackGSurface(float depth, uint obj, float3 normal, float3 albedo, float rough)
{
    return uint3((asuint(max(depth, 1.0e-4)) & 0xFFFFFF00u) | (obj & 0xFFu), PackNormal(normal),
                 PackAlbedoRough(albedo, rough));
}

uint3 PackGSky(float3 sky)
{
    return uint3(asuint(-1.0), PackHalf2(sky.r, sky.g), PackHalf2(sky.b, 0.0));
}

GSample DecodeG(uint3 g)
{
    GSample s;
    // The centre of the truncated range, so the error is symmetric.
    s.depth = asfloat((g.x & 0xFFFFFF00u) | 0x80u);
    s.hit = s.depth > 0.0;
    s.normal = UnpackNormal(g.y);
    s.albedo = UnpackAlbedo(g.z);
    s.rough = UnpackRough(g.z);
    s.obj = s.hit ? (g.x & 0xFFu) : NO_OBJECT;
    float2 rg = UnpackHalf2(g.y);
    float2 b = UnpackHalf2(g.z);
    s.sky = float3(rg, b.x);
    return s;
}

// The object index of a packed G-buffer word, NO_OBJECT for the sky.
uint GObject(uint gx)
{
    return asfloat(gx) > 0.0 ? (gx & 0xFFu) : NO_OBJECT;
}

float3 SpecularF0(float3 albedo, float metal, float ior, float specScale)
{
    float dielectric = Sq((ior - 1.0) / (ior + 1.0)) * specScale;
    return lerp(float3(dielectric, dielectric, dielectric), albedo, metal);
}

// Irradiance arriving at a surface with normal `n` from the whole environment
// (sky above the horizon, sunlit ground below, the sun disc excluded), from
// the nine SH coefficients the CPU projects whenever the sun moves. Used
// outside the probe volume and as the probes' fallback.
float3 AmbientIrradiance(float3 n)
{
    float3 e = AmbientSh[0].rgb * 0.282095;
    e += AmbientSh[1].rgb * (0.488603 * n.y);
    e += AmbientSh[2].rgb * (0.488603 * n.z);
    e += AmbientSh[3].rgb * (0.488603 * n.x);
    e += AmbientSh[4].rgb * (1.092548 * n.x * n.y);
    e += AmbientSh[5].rgb * (1.092548 * n.y * n.z);
    e += AmbientSh[6].rgb * (0.315392 * (3.0 * n.z * n.z - 1.0));
    e += AmbientSh[7].rgb * (1.092548 * n.x * n.z);
    e += AmbientSh[8].rgb * (0.546274 * (n.x * n.x - n.y * n.y));
    return max(e, 0.0);
}

// --------------------------------------------------------------------------
// The sun as a deterministic light. Its visibility (with an analytic soft
// penumbra) is evaluated per render pixel by lightvis.hlsl.
// --------------------------------------------------------------------------

uint PackSunVisibility(float3 v)
{
    uint3 q = (uint3)round(saturate(v) * 1023.0);
    return q.r | (q.g << 10) | (q.b << 20);
}

float3 UnpackSunVisibility(uint v)
{
    return float3(v & 1023u, (v >> 10) & 1023u, (v >> 20) & 1023u) * (1.0 / 1023.0);
}

// Irradiance the unoccluded sun disc delivers to a surface facing it.
float3 SunIrradiance()
{
    return SunRadiance.rgb * (TWO_PI * (1.0 - SunDir.w));
}

// Lambert + GGX (Smith, Schlick) for the sun direction: f * cos, split into
// diffuse and specular.
void SunBsdf(float3 n, float3 v, float3 albedo, float rough, float metal, float ior, float specScale,
             out float3 fd, out float3 fs)
{
    fd = float3(0.0, 0.0, 0.0);
    fs = float3(0.0, 0.0, 0.0);
    float3 l = SunDir.xyz;
    float NoL = dot(n, l);
    float NoV = dot(n, v);
    if (NoL <= 0.0 || NoV <= 0.0)
        return;
    float3 h = normalize(v + l);
    float NoH = saturate(dot(n, h));
    float VoH = saturate(dot(v, h));
    float alpha = max(rough * rough, 0.0015);
    float a2 = alpha * alpha;
    float3 f0 = SpecularF0(albedo, metal, ior, specScale);
    float3 F = f0 + (1.0 - f0) * pow(1.0 - VoH, 5.0);
    float d = (NoH * a2 - NoH) * NoH + 1.0;
    float D = a2 / (PI * d * d);
    float gv = 2.0 * NoV / (NoV + sqrt(a2 + (1.0 - a2) * NoV * NoV));
    float gl = 2.0 * NoL / (NoL + sqrt(a2 + (1.0 - a2) * NoL * NoL));
    fs = F * (D * gv * gl * 0.25 / NoV);
    fd = albedo * (1.0 - metal) * (1.0 - F) * (INV_PI * NoL);
}

// Exponential height fog (in the manner of Unreal's Exponential Height Fog):
// analytic, so it is the same every frame. Returns the transmittance along a
// ray of length `dist` from `ro` in direction `rd`.
float FogTransmittance(float3 ro, float3 rd, float dist)
{
    float density = Fog.x;
    float falloff = max(Fog.y, 1.0e-4);
    float h0 = max(ro.y, 0.0);
    float dy = rd.y * dist;
    // Integral of density * exp(-falloff * y) along the ray.
    float integral = abs(dy) > 1.0e-4
                         ? (exp(-falloff * h0) - exp(-falloff * max(h0 + dy, 0.0))) / (falloff * rd.y)
                         : exp(-falloff * h0) * dist;
    return exp(-density * max(integral, 0.0));
}

// Edge list entries (shade.hlsl -> edge.hlsl): x in bits 0-15, y in bits
// 16-30, and this bit for a pixel whose only edge is one seen in a mirror or
// glass (its surface is smooth, so a few reflection samples resolve it).
static const uint kEdgeReflectionOnly = 0x80000000u;
