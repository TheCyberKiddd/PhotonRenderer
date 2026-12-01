// 20_still_life: a path-traced hero frame.
//
// A sunlit still life on a walnut counter -- a glazed vase, a porcelain bowl of
// oranges, a wine glass, a copper cup and three steel bearings -- inside a
// plaster room whose only light is a paned window: a warm sun and a blue sky.
//
// Every earlier sample rasterizes and approximates the light it cannot reach.
// This one integrates it. It is a unidirectional path tracer built on the
// pieces the renderer already ships:
//
//   raytrace.h      the BLAS/TLAS hierarchy every ray is traced against
//   pbr.h           EvaluateGgxBrdf, the same Cook-Torrance the forward path uses
//   post_process.h  bloom, exposure, ACES tone mapping and the colour grade
//   jobs            one job per scanline
//
// What the sample adds on top is the integrator: GGX visible-normal importance
// sampling, next-event estimation of the sun and of the sky through the window
// (treated as a portal) with multiple importance sampling, a smooth dielectric
// for glass, a thin-lens camera, and procedural wood, plaster and citrus.
//
// Usage: cyber_sample_still_life [directory] [width] [height] [samples] [per-pass]
// It accumulates progressively and rewrites still_life.ppm / still_life.bmp
// after every pass, so a long render can be watched or stopped early.

#include <cyber/core/result.h>
#include <cyber/jobs/job_system.h>
#include <cyber/math/mat4.h>
#include <cyber/math/vec2.h>
#include <cyber/math/vec3.h>
#include <cyber/memory/dynamic_array.h>
#include <cyber/memory/heap_allocator.h>
#include <cyber/memory/span.h>
#include <cyber/software/framebuffer.h>
#include <cyber/software/image_io.h>
#include <cyber/software/pbr.h>
#include <cyber/software/post_process.h>
#include <cyber/software/raytrace.h>
#include <cyber/software/shading.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

using namespace cyber::memory;
using namespace cyber::software;
using cyber::core::f32;
using cyber::core::f64;
using cyber::core::i32;
using cyber::core::u32;
using cyber::core::u64;
using cyber::core::u8;
using cyber::core::usize;
using cyber::math::Color;
using cyber::math::Cross;
using cyber::math::Dot;
using cyber::math::Mat4;
using cyber::math::Normalize;
using cyber::math::Vec2;
using cyber::math::Vec3;

namespace
{

constexpr f32 kPi = 3.14159265358979f;
constexpr f32 kInvPi = 1.0f / kPi;

// -----------------------------------------------------------------------
// Small math
// -----------------------------------------------------------------------

Vec3 Mul(const Vec3& a, const Vec3& b) noexcept
{
    return Vec3{a.x * b.x, a.y * b.y, a.z * b.z};
}

Vec3 Mix(const Vec3& a, const Vec3& b, f32 t) noexcept
{
    return a + (b - a) * t;
}

f32 Saturate(f32 v) noexcept
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

f32 MaxComponent(const Vec3& v) noexcept
{
    return std::max(v.x, std::max(v.y, v.z));
}

f32 Luma(const Vec3& v) noexcept
{
    return 0.2126f * v.x + 0.7152f * v.y + 0.0722f * v.z;
}

bool Finite(const Vec3& v) noexcept
{
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// Branchless orthonormal basis (Duff et al.).
void Basis(const Vec3& n, Vec3& t, Vec3& b) noexcept
{
    const f32 sign = n.z >= 0.0f ? 1.0f : -1.0f;
    const f32 a = -1.0f / (sign + n.z);
    const f32 c = n.x * n.y * a;
    t = Vec3{1.0f + sign * n.x * n.x * a, sign * c, -sign * n.x};
    b = Vec3{c, sign + n.y * n.y * a, -n.y};
}

struct Rng
{
    u64 state = 0x853c49e6748fea9bULL;

    u32 Next() noexcept
    {
        const u64 old = state;
        state = old * 6364136223846793005ULL + 1442695040888963407ULL;
        const u32 xorshifted = static_cast<u32>(((old >> 18u) ^ old) >> 27u);
        const u32 rot = static_cast<u32>(old >> 59u);
        return (xorshifted >> rot) | (xorshifted << ((32u - rot) & 31u));
    }

    f32 Float() noexcept
    {
        return static_cast<f32>(Next() >> 8) * (1.0f / 16777216.0f);
    }
};

u32 HashU(u32 x) noexcept
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

f32 Hash3(i32 x, i32 y, i32 z) noexcept
{
    const u32 h = HashU(static_cast<u32>(x) * 73856093U ^
                        HashU(static_cast<u32>(y) * 19349663U ^
                              HashU(static_cast<u32>(z) * 83492791U + 0x9e3779b9U)));
    return static_cast<f32>(h >> 8) * (1.0f / 16777216.0f);
}

f32 ValueNoise(const Vec3& p) noexcept
{
    const f32 fx = std::floor(p.x);
    const f32 fy = std::floor(p.y);
    const f32 fz = std::floor(p.z);
    const i32 ix = static_cast<i32>(fx);
    const i32 iy = static_cast<i32>(fy);
    const i32 iz = static_cast<i32>(fz);
    f32 tx = p.x - fx;
    f32 ty = p.y - fy;
    f32 tz = p.z - fz;
    tx = tx * tx * (3.0f - 2.0f * tx);
    ty = ty * ty * (3.0f - 2.0f * ty);
    tz = tz * tz * (3.0f - 2.0f * tz);
    const auto lerp = [](f32 a, f32 b, f32 t) { return a + (b - a) * t; };
    const f32 x00 = lerp(Hash3(ix, iy, iz), Hash3(ix + 1, iy, iz), tx);
    const f32 x10 = lerp(Hash3(ix, iy + 1, iz), Hash3(ix + 1, iy + 1, iz), tx);
    const f32 x01 = lerp(Hash3(ix, iy, iz + 1), Hash3(ix + 1, iy, iz + 1), tx);
    const f32 x11 = lerp(Hash3(ix, iy + 1, iz + 1), Hash3(ix + 1, iy + 1, iz + 1), tx);
    return lerp(lerp(x00, x10, ty), lerp(x01, x11, ty), tz);
}

f32 Fbm(Vec3 p, u32 octaves) noexcept
{
    f32 sum = 0.0f;
    f32 amplitude = 0.5f;
    f32 total = 0.0f;
    for (u32 octave = 0; octave < octaves; ++octave)
    {
        sum += ValueNoise(p) * amplitude;
        total += amplitude;
        amplitude *= 0.5f;
        p = p * 2.03f + Vec3{17.1f, 3.7f, 9.2f};
    }
    return sum / total;
}

// -----------------------------------------------------------------------
// Geometry
// -----------------------------------------------------------------------

using Mesh = DynamicArray<VertexInput>;
bool gMeshFailed = false;

// The ray tracer derives front and back from the winding, so every triangle is
// wound to agree with the normals it carries: a front-face hit is always a hit
// from outside the solid, which is what the glass needs to know.
void Tri(Mesh& mesh, Vec3 a, Vec3 na, Vec3 b, Vec3 nb, Vec3 c, Vec3 nc)
{
    if (Dot(Cross(b - a, c - a), na + nb + nc) < 0.0f)
    {
        std::swap(b, c);
        std::swap(nb, nc);
    }
    VertexInput vertex{};
    vertex.position = a;
    vertex.normal = na;
    gMeshFailed = !mesh.TryPushBack(vertex) || gMeshFailed;
    vertex.position = b;
    vertex.normal = nb;
    gMeshFailed = !mesh.TryPushBack(vertex) || gMeshFailed;
    vertex.position = c;
    vertex.normal = nc;
    gMeshFailed = !mesh.TryPushBack(vertex) || gMeshFailed;
}

void Quad(Mesh& mesh, const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& d, const Vec3& n)
{
    Tri(mesh, a, n, b, n, c, n);
    Tri(mesh, a, n, c, n, d, n);
}

void Box(Mesh& mesh, const Vec3& lo, const Vec3& hi)
{
    Quad(mesh, Vec3{lo.x, lo.y, hi.z}, Vec3{hi.x, lo.y, hi.z}, Vec3{hi.x, hi.y, hi.z},
         Vec3{lo.x, hi.y, hi.z}, Vec3{0.0f, 0.0f, 1.0f});
    Quad(mesh, Vec3{lo.x, lo.y, lo.z}, Vec3{hi.x, lo.y, lo.z}, Vec3{hi.x, hi.y, lo.z},
         Vec3{lo.x, hi.y, lo.z}, Vec3{0.0f, 0.0f, -1.0f});
    Quad(mesh, Vec3{hi.x, lo.y, lo.z}, Vec3{hi.x, lo.y, hi.z}, Vec3{hi.x, hi.y, hi.z},
         Vec3{hi.x, hi.y, lo.z}, Vec3{1.0f, 0.0f, 0.0f});
    Quad(mesh, Vec3{lo.x, lo.y, lo.z}, Vec3{lo.x, lo.y, hi.z}, Vec3{lo.x, hi.y, hi.z},
         Vec3{lo.x, hi.y, lo.z}, Vec3{-1.0f, 0.0f, 0.0f});
    Quad(mesh, Vec3{lo.x, hi.y, lo.z}, Vec3{hi.x, hi.y, lo.z}, Vec3{hi.x, hi.y, hi.z},
         Vec3{lo.x, hi.y, hi.z}, Vec3{0.0f, 1.0f, 0.0f});
    Quad(mesh, Vec3{lo.x, lo.y, lo.z}, Vec3{hi.x, lo.y, lo.z}, Vec3{hi.x, lo.y, hi.z},
         Vec3{lo.x, lo.y, hi.z}, Vec3{0.0f, -1.0f, 0.0f});
}

void Sphere(Mesh& mesh, const Vec3& center, f32 radius, u32 segments = 72, u32 rings = 44)
{
    const auto normalAt = [](f32 theta, f32 phi) {
        return Vec3{std::sin(theta) * std::cos(phi), std::cos(theta),
                    std::sin(theta) * std::sin(phi)};
    };
    for (u32 ring = 0; ring < rings; ++ring)
    {
        const f32 theta0 = static_cast<f32>(ring) / static_cast<f32>(rings) * kPi;
        const f32 theta1 = static_cast<f32>(ring + 1) / static_cast<f32>(rings) * kPi;
        for (u32 segment = 0; segment < segments; ++segment)
        {
            const f32 phi0 = static_cast<f32>(segment) / static_cast<f32>(segments) * 2.0f * kPi;
            const f32 phi1 =
                static_cast<f32>(segment + 1) / static_cast<f32>(segments) * 2.0f * kPi;
            const Vec3 n00 = normalAt(theta0, phi0);
            const Vec3 n01 = normalAt(theta0, phi1);
            const Vec3 n10 = normalAt(theta1, phi0);
            const Vec3 n11 = normalAt(theta1, phi1);
            Tri(mesh, center + n00 * radius, n00, center + n10 * radius, n10, center + n11 * radius,
                n11);
            Tri(mesh, center + n00 * radius, n00, center + n11 * radius, n11, center + n01 * radius,
                n01);
        }
    }
}

// A profile in the (radius, height) plane, drawn from the axis out along the
// base, up the outside, over the rim and back down the inside to the axis.
// Travelling that way the solid is always on the left, so (dy, -dr) points out
// of it everywhere, into the room and into the cavity alike.
struct Profile
{
    static constexpr u32 kCapacity = 512;
    Vec2 points[kCapacity]{};
    u32 count = 0;

    void To(f32 r, f32 y)
    {
        if (count < kCapacity)
        {
            points[count++] = Vec2{r, y};
        }
    }

    void Curve(const Vec2& c1, const Vec2& c2, const Vec2& end, u32 steps = 20)
    {
        const Vec2 start = points[count - 1];
        for (u32 step = 1; step <= steps; ++step)
        {
            const f32 t = static_cast<f32>(step) / static_cast<f32>(steps);
            const f32 s = 1.0f - t;
            const f32 w0 = s * s * s;
            const f32 w1 = 3.0f * s * s * t;
            const f32 w2 = 3.0f * s * t * t;
            const f32 w3 = t * t * t;
            To(w0 * start.x + w1 * c1.x + w2 * c2.x + w3 * end.x,
               w0 * start.y + w1 * c1.y + w2 * c2.y + w3 * end.y);
        }
    }
};

// Revolves a profile about the vertical axis through `base`. Neighbouring
// profile segments share a normal unless they meet at more than a crease angle,
// so a curve is smooth and a rim or a foot keeps its edge.
void Lathe(Mesh& mesh, const Vec3& base, const Profile& profile, u32 segments = 112)
{
    constexpr f32 kCreaseCosine = 0.82f;
    static Vec2 segmentNormal[Profile::kCapacity];
    const u32 segmentCount = profile.count - 1;
    for (u32 i = 0; i < segmentCount; ++i)
    {
        const Vec2 d{profile.points[i + 1].x - profile.points[i].x,
                     profile.points[i + 1].y - profile.points[i].y};
        const f32 length = std::sqrt(d.x * d.x + d.y * d.y);
        segmentNormal[i] = length > 0.0f ? Vec2{d.y / length, -d.x / length} : Vec2{1.0f, 0.0f};
    }
    const auto blend = [](const Vec2& a, const Vec2& b)
    {
        if (a.x * b.x + a.y * b.y < kCreaseCosine)
        {
            return a;
        }
        const Vec2 sum{a.x + b.x, a.y + b.y};
        const f32 length = std::sqrt(sum.x * sum.x + sum.y * sum.y);
        return Vec2{sum.x / length, sum.y / length};
    };
    for (u32 i = 0; i < segmentCount; ++i)
    {
        const Vec2 p0 = profile.points[i];
        const Vec2 p1 = profile.points[i + 1];
        const Vec2 n0 = i > 0 ? blend(segmentNormal[i], segmentNormal[i - 1]) : segmentNormal[i];
        const Vec2 n1 =
            i + 1 < segmentCount ? blend(segmentNormal[i], segmentNormal[i + 1]) : segmentNormal[i];
        for (u32 j = 0; j < segments; ++j)
        {
            const f32 a0 = static_cast<f32>(j) / static_cast<f32>(segments) * 2.0f * kPi;
            const f32 a1 = static_cast<f32>(j + 1) / static_cast<f32>(segments) * 2.0f * kPi;
            const f32 c0 = std::cos(a0);
            const f32 s0 = std::sin(a0);
            const f32 c1 = std::cos(a1);
            const f32 s1 = std::sin(a1);
            const Vec3 p00 = base + Vec3{p0.x * c0, p0.y, p0.x * s0};
            const Vec3 p01 = base + Vec3{p0.x * c1, p0.y, p0.x * s1};
            const Vec3 p10 = base + Vec3{p1.x * c0, p1.y, p1.x * s0};
            const Vec3 p11 = base + Vec3{p1.x * c1, p1.y, p1.x * s1};
            const Vec3 n00{n0.x * c0, n0.y, n0.x * s0};
            const Vec3 n01{n0.x * c1, n0.y, n0.x * s1};
            const Vec3 n10{n1.x * c0, n1.y, n1.x * s0};
            const Vec3 n11{n1.x * c1, n1.y, n1.x * s1};
            Tri(mesh, p00, n00, p10, n10, p11, n11);
            Tri(mesh, p00, n00, p11, n11, p01, n01);
        }
    }
}

// -----------------------------------------------------------------------
// Scene constants
// -----------------------------------------------------------------------

enum MaterialId : u32
{
    kMatPlaster = 0,
    kMatWood,
    kMatFrame,
    kMatVase,
    kMatBowl,
    kMatOrange,
    kMatStem,
    kMatCopper,
    kMatSteel,
    kMatGlass,
    kMatCount
};

constexpr u32 kMaskOpaque = 0x01U;
constexpr u32 kMaskGlass = 0x02U;
constexpr f32 kGlassIor = 1.52f;

// The room. The counter top is the plane y = 0.
constexpr f32 kRoomX0 = -1.8f;
constexpr f32 kRoomX1 = 2.2f;
constexpr f32 kRoomZ0 = -0.9f;
constexpr f32 kRoomZ1 = 3.2f;
constexpr f32 kRoomY1 = 2.2f;

// The window in the left wall, which is also the portal the sky is sampled
// through.
constexpr f32 kWinZ0 = -0.55f;
constexpr f32 kWinZ1 = 1.25f;
constexpr f32 kWinY0 = 0.30f;
constexpr f32 kWinY1 = 1.70f;
constexpr f32 kWinArea = (kWinZ1 - kWinZ0) * (kWinY1 - kWinY0);
constexpr f32 kWallThickness = 0.16f;

// Direction the sunlight travels, and its irradiance on a facing surface.
const Vec3 kSunTravel = Normalize(Vec3{1.0f, -0.72f, -0.30f});
const Vec3 kSunIrradiance{10.5f, 8.7f, 6.6f};
// Slightly wider than the real 0.27 degrees: a hint of haze.
constexpr f32 kSunAngularRadius = 0.0075f;

struct SceneMaterial
{
    Vec3 base{0.8f, 0.8f, 0.8f};
    f32 metallic = 0.0f;
    f32 roughness = 0.5f;
    bool glass = false;
};

struct Surface
{
    Vec3 base;
    f32 metallic;
    f32 roughness;
    Vec3 normal;
};

// -----------------------------------------------------------------------
// Procedural surfaces
// -----------------------------------------------------------------------

constexpr f32 kPlankWidth = 0.17f;

struct WoodSample
{
    f32 streak;
    f32 ring;
    f32 seam;
    f32 tint;
};

WoodSample SampleWood(const Vec3& p) noexcept
{
    const f32 zk = p.z / kPlankWidth;
    const f32 plank = std::floor(zk);
    const i32 k = static_cast<i32>(plank);
    const f32 local = zk - plank;
    const f32 offset = Hash3(k, 7, 1) * 10.0f;
    const f32 x = p.x + offset;
    const f32 warp = Fbm(Vec3{x * 1.3f, plank * 3.1f, p.z * 7.0f}, 3);
    WoodSample sample{};
    sample.ring = std::sin(p.z * 55.0f + warp * 17.0f + offset);
    sample.streak = Fbm(Vec3{x * 3.0f, plank * 5.7f, p.z * 140.0f}, 3);
    sample.seam = std::min(local, 1.0f - local) * kPlankWidth;
    sample.tint = 0.80f + 0.40f * Hash3(k, 3, 9);
    return sample;
}

f32 WoodHeight(const Vec3& p) noexcept
{
    const WoodSample s = SampleWood(p);
    const f32 groove = s.seam < 0.0016f ? (0.0016f - s.seam) * 500.0f : 0.0f;
    return 0.55f * s.streak + 0.12f * s.ring - groove;
}

f32 PlasterHeight(const Vec3& p) noexcept
{
    return Fbm(p * 42.0f, 3);
}

f32 OrangeHeight(const Vec3& p) noexcept
{
    return 0.65f * ValueNoise(p * 310.0f) + 0.35f * ValueNoise(p * 95.0f);
}

template <typename HeightFn>
Vec3 Bump(const Vec3& p, const Vec3& n, f32 strength, f32 epsilon, HeightFn height) noexcept
{
    const f32 h = height(p);
    const Vec3 gradient{(height(p + Vec3{epsilon, 0.0f, 0.0f}) - h) / epsilon,
                        (height(p + Vec3{0.0f, epsilon, 0.0f}) - h) / epsilon,
                        (height(p + Vec3{0.0f, 0.0f, epsilon}) - h) / epsilon};
    const Vec3 tangential = gradient - n * Dot(gradient, n);
    return Normalize(n - tangential * strength);
}

Surface EvaluateSurface(u32 id, const SceneMaterial& material, const Vec3& p,
                        const Vec3& n) noexcept
{
    Surface surface{material.base, material.metallic, material.roughness, n};
    switch (id)
    {
    case kMatWood:
    {
        const WoodSample s = SampleWood(p);
        const f32 t = Saturate(0.48f + 0.27f * s.ring + 0.60f * (s.streak - 0.5f));
        const Vec3 dark{0.150f, 0.078f, 0.040f};
        const Vec3 light{0.430f, 0.255f, 0.130f};
        surface.base = Mix(dark, light, t) * s.tint;
        if (s.seam < 0.0016f)
        {
            surface.base = surface.base * (0.25f + 0.75f * s.seam / 0.0016f);
        }
        surface.roughness = 0.24f + 0.22f * s.streak;
        surface.normal = Bump(p, n, 0.0016f, 0.0006f, WoodHeight);
        break;
    }
    case kMatPlaster:
    {
        const f32 mottle = Fbm(p * 2.6f, 3);
        surface.base = material.base * (0.92f + 0.10f * mottle);
        surface.normal = Bump(p, n, 0.0016f, 0.0015f, PlasterHeight);
        break;
    }
    case kMatOrange:
    {
        const f32 mottle = Fbm(p * 26.0f, 2);
        surface.base = Mix(Vec3{0.900f, 0.300f, 0.020f}, Vec3{0.960f, 0.430f, 0.040f}, mottle);
        surface.roughness = 0.30f + 0.12f * mottle;
        surface.normal = Bump(p, n, 0.0014f, 0.0004f, OrangeHeight);
        break;
    }
    case kMatCopper:
    {
        const f32 wear = Fbm(Vec3{p.x * 60.0f, p.y * 9.0f, p.z * 60.0f}, 3);
        surface.roughness = 0.16f + 0.16f * wear;
        break;
    }
    case kMatVase:
    {
        // A glaze that pools darker where it ran.
        const f32 run = Fbm(Vec3{p.x * 14.0f, p.y * 5.0f, p.z * 14.0f}, 3);
        surface.base = Mix(material.base * 0.75f, material.base * 1.25f, run);
        break;
    }
    default:
        break;
    }
    return surface;
}

// Radiance of the world outside the window: a sky gradient, a line of trees
// low on the horizon, and the ground below it. No sun disk -- the sun is a
// light of its own and is only ever reached by next-event estimation.
Vec3 Sky(const Vec3& d) noexcept
{
    if (d.y < 0.0f)
    {
        return Mix(Vec3{0.230f, 0.215f, 0.170f}, Vec3{0.090f, 0.110f, 0.060f},
                   Saturate(-d.y * 3.0f));
    }
    const f32 t = std::pow(d.y, 0.45f);
    Vec3 sky = Mix(Vec3{1.300f, 1.340f, 1.420f}, Vec3{0.270f, 0.480f, 1.020f}, t);
    if (d.y < 0.24f)
    {
        const f32 canopy = Fbm(Vec3{d.x * 9.0f, d.y * 5.0f, d.z * 9.0f}, 3);
        if (d.y < 0.05f + 0.20f * canopy)
        {
            const f32 leaf = Fbm(Vec3{d.x * 40.0f, d.y * 40.0f, d.z * 40.0f}, 2);
            sky = Vec3{0.040f, 0.085f, 0.022f} * (0.5f + 1.3f * leaf);
        }
    }
    return sky;
}

// -----------------------------------------------------------------------
// BSDF
// -----------------------------------------------------------------------

constexpr f32 kMinimumRoughness = 0.045f;  // pbr.cpp clamps to the same value.

f32 SmithG1(f32 nDotX, f32 alpha) noexcept
{
    const f32 a2 = alpha * alpha;
    const f32 denominator = nDotX + std::sqrt(a2 + (1.0f - a2) * nDotX * nDotX);
    return denominator > 0.0f ? (2.0f * nDotX) / denominator : 0.0f;
}

f32 GgxD(f32 nDotH, f32 alpha) noexcept
{
    const f32 a2 = alpha * alpha;
    const f32 d = nDotH * nDotH * (a2 - 1.0f) + 1.0f;
    return a2 / std::max(kPi * d * d, 1.0e-7f);
}

PbrMaterial ToPbr(const Surface& surface) noexcept
{
    PbrMaterial material{};
    material.baseColor = Color{surface.base.x, surface.base.y, surface.base.z, 1.0f};
    material.metallic = surface.metallic;
    material.roughness = surface.roughness;
    return material;
}

// Probability of sampling the specular lobe rather than the diffuse one.
f32 SpecularProbability(const Surface& surface, f32 nDotV) noexcept
{
    if (surface.metallic >= 1.0f)
    {
        return 1.0f;
    }
    const Vec3 f0 = Mix(Vec3{0.04f}, surface.base, surface.metallic);
    const f32 m = 1.0f - nDotV;
    const f32 m5 = m * m * m * m * m;
    const f32 specular = Luma(f0 + (Vec3{1.0f} - f0) * m5);
    const f32 diffuse = Luma(surface.base) * (1.0f - surface.metallic) * (1.0f - specular);
    return std::clamp(specular / std::max(specular + diffuse, 1.0e-4f), 0.12f, 0.90f);
}

f32 BsdfPdf(const Surface& surface, const Vec3& n, const Vec3& v, const Vec3& l) noexcept
{
    const f32 nDotV = Dot(n, v);
    const f32 nDotL = Dot(n, l);
    if (nDotV <= 0.0f || nDotL <= 0.0f)
    {
        return 0.0f;
    }
    const f32 roughness = std::clamp(surface.roughness, kMinimumRoughness, 1.0f);
    const f32 alpha = roughness * roughness;
    const Vec3 h = Normalize(v + l);
    const f32 specularPdf =
        GgxD(Saturate(Dot(n, h)), alpha) * SmithG1(nDotV, alpha) / (4.0f * nDotV);
    const f32 pSpecular = SpecularProbability(surface, nDotV);
    return pSpecular * specularPdf + (1.0f - pSpecular) * nDotL * kInvPi;
}

// Draws a direction from the mixture of the GGX visible-normal distribution
// and a cosine lobe. Returns false when the draw lands below the surface.
bool SampleBsdf(const Surface& surface, const Vec3& n, const Vec3& v, Rng& rng, Vec3& l) noexcept
{
    const f32 nDotV = Dot(n, v);
    const f32 pSpecular = SpecularProbability(surface, nDotV);
    Vec3 t;
    Vec3 b;
    Basis(n, t, b);
    const f32 u1 = rng.Float();
    const f32 u2 = rng.Float();
    if (rng.Float() < pSpecular)
    {
        const f32 roughness = std::clamp(surface.roughness, kMinimumRoughness, 1.0f);
        const f32 alpha = roughness * roughness;
        // Heitz 2018, sampling the GGX distribution of visible normals.
        const Vec3 ve{Dot(v, t), Dot(v, b), nDotV};
        const Vec3 vh = Normalize(Vec3{alpha * ve.x, alpha * ve.y, ve.z});
        const f32 lengthSquared = vh.x * vh.x + vh.y * vh.y;
        const Vec3 t1 = lengthSquared > 0.0f
                            ? Vec3{-vh.y, vh.x, 0.0f} * (1.0f / std::sqrt(lengthSquared))
                            : Vec3{1.0f, 0.0f, 0.0f};
        const Vec3 t2 = Cross(vh, t1);
        const f32 r = std::sqrt(u1);
        const f32 phi = 2.0f * kPi * u2;
        const f32 a = r * std::cos(phi);
        f32 c = r * std::sin(phi);
        const f32 s = 0.5f * (1.0f + vh.z);
        c = (1.0f - s) * std::sqrt(std::max(0.0f, 1.0f - a * a)) + s * c;
        const Vec3 nh = t1 * a + t2 * c + vh * std::sqrt(std::max(0.0f, 1.0f - a * a - c * c));
        const Vec3 he = Normalize(Vec3{alpha * nh.x, alpha * nh.y, std::max(0.0f, nh.z)});
        const Vec3 h = t * he.x + b * he.y + n * he.z;
        l = h * (2.0f * Dot(v, h)) - v;
    }
    else
    {
        const f32 r = std::sqrt(u1);
        const f32 phi = 2.0f * kPi * u2;
        l = t * (r * std::cos(phi)) + b * (r * std::sin(phi)) +
            n * std::sqrt(std::max(0.0f, 1.0f - u1));
    }
    return Dot(n, l) > 0.0f;
}

// Unpolarized Fresnel reflectance of a smooth dielectric. eta is n_i / n_t.
f32 FresnelDielectric(f32 cosI, f32 eta) noexcept
{
    const f32 sin2T = eta * eta * (1.0f - cosI * cosI);
    if (sin2T >= 1.0f)
    {
        return 1.0f;
    }
    const f32 cosT = std::sqrt(1.0f - sin2T);
    const f32 rs = (eta * cosI - cosT) / (eta * cosI + cosT);
    const f32 rp = (cosI - eta * cosT) / (cosI + eta * cosT);
    return 0.5f * (rs * rs + rp * rp);
}

// -----------------------------------------------------------------------
// Integrator
// -----------------------------------------------------------------------

struct LensCamera
{
    Vec3 eye;
    Vec3 forward;
    Vec3 right;
    Vec3 up;
    f32 tanHalfX = 0.0f;
    f32 tanHalfY = 0.0f;
    f32 lensRadius = 0.0f;
    f32 focusDistance = 1.0f;
};

struct RenderContext
{
    const TopLevelAccelerationStructure* scene = nullptr;
    const SceneMaterial* materials = nullptr;
    LensCamera camera{};
    i32 width = 0;
    i32 height = 0;
    u32 samplesPerPass = 1;
    u32 pass = 0;
    f32* accumulation = nullptr;  // RGB sums, three floats per pixel.
    u64* rayCounts = nullptr;     // One counter per scanline.
};

constexpr u32 kMaxBounces = 9;
constexpr u32 kMaxGlassEvents = 24;
// Radiance one indirect vertex may add. Bounds the fireflies of the paths a
// unidirectional tracer samples badly, at the cost of a little lost energy.
constexpr f32 kIndirectClamp = 14.0f;

// How much light survives the straight line from `origin` along `direction`.
// Opaque geometry blocks it. Glass does not: it passes what Fresnel does not
// reflect at each interface, with no bending. That is not a caustic, but it
// gives a glass a shadow with dark rims and a bright body instead of the solid
// black one a plain shadow ray would cast.
f32 Transmittance(const RenderContext& context, const Vec3& origin, const Vec3& direction,
                  u64& rays) noexcept
{
    RayDesc ray{};
    ray.origin = origin;
    ray.direction = direction;
    ++rays;
    if (context.scene->IntersectAny(ray, kMaskOpaque))
    {
        return 0.0f;
    }
    f32 transmittance = 1.0f;
    for (u32 event = 0; event < kMaxGlassEvents; ++event)
    {
        RayHit hit{};
        ++rays;
        if (!context.scene->Intersect(ray, hit, kMaskGlass))
        {
            break;
        }
        const f32 cosine = std::fabs(Dot(direction, hit.shadingNormal));
        transmittance *= 1.0f - FresnelDielectric(cosine, 1.0f / kGlassIor);
        ray.tMin = hit.distance + 2.0e-4f;
    }
    return transmittance;
}

// Solid-angle density of sampling `direction` from `origin` through the window.
f32 PortalPdf(const Vec3& origin, const Vec3& direction) noexcept
{
    if (direction.x >= -1.0e-5f)
    {
        return 0.0f;
    }
    const f32 t = (kRoomX0 - origin.x) / direction.x;
    if (t <= 0.0f)
    {
        return 0.0f;
    }
    const f32 y = origin.y + direction.y * t;
    const f32 z = origin.z + direction.z * t;
    if (y < kWinY0 || y > kWinY1 || z < kWinZ0 || z > kWinZ1)
    {
        return 0.0f;
    }
    return t * t / (kWinArea * -direction.x);
}

Vec3 ClampRadiance(const Vec3& value, f32 limit) noexcept
{
    const f32 peak = MaxComponent(value);
    return peak > limit ? value * (limit / peak) : value;
}

Vec3 TracePath(const RenderContext& context, RayDesc ray, Rng& rng, u64& rays) noexcept
{
    Vec3 radiance{0.0f};
    Vec3 throughput{1.0f};
    // True while every bounce so far was a mirror-like event, so the path still
    // sees the world the way the eye would.
    bool sharpChain = true;
    bool lastWasGlass = false;
    f32 lastPdf = 0.0f;
    u32 glassEvents = 0;

    for (u32 bounce = 0; bounce < kMaxBounces;)
    {
        RayHit hit{};
        ++rays;
        if (!context.scene->Intersect(ray, hit))
        {
            f32 weight = 1.0f;
            if (!sharpChain)
            {
                if (lastWasGlass)
                {
                    // Reached through glass from a rough surface: that light was
                    // already counted by the transmitting shadow ray.
                    weight = 0.0f;
                }
                else
                {
                    const f32 portal = PortalPdf(ray.origin, ray.direction);
                    weight = portal > 0.0f ? lastPdf / (lastPdf + portal) : 1.0f;
                }
            }
            const Vec3 sky = Mul(throughput, Sky(ray.direction)) * weight;
            radiance += bounce > 0 && !sharpChain ? ClampRadiance(sky, kIndirectClamp) : sky;
            break;
        }

        const SceneMaterial& material = context.materials[hit.instanceId];
        const Vec3 v = -ray.direction;

        if (material.glass)
        {
            if (++glassEvents > kMaxGlassEvents)
            {
                break;
            }
            const Vec3 n = hit.shadingNormal;
            const f32 cosI = std::min(1.0f, std::max(1.0e-4f, Dot(v, n)));
            const f32 eta = hit.frontFace ? 1.0f / kGlassIor : kGlassIor;
            const f32 reflectance = FresnelDielectric(cosI, eta);
            if (rng.Float() < reflectance)
            {
                ray.direction = Normalize(n * (2.0f * cosI) - v);
                ray.origin = OffsetRayOrigin(hit.position, hit.geometricNormal, 2.0f);
            }
            else
            {
                const f32 cosT = std::sqrt(std::max(0.0f, 1.0f - eta * eta * (1.0f - cosI * cosI)));
                ray.direction = Normalize(ray.direction * eta + n * (eta * cosI - cosT));
                ray.origin = OffsetRayOrigin(hit.position, -hit.geometricNormal, 2.0f);
            }
            lastWasGlass = true;
            continue;
        }

        Surface surface =
            EvaluateSurface(hit.instanceId, material, hit.position, hit.shadingNormal);
        Vec3 n = surface.normal;
        const Vec3 ng = hit.geometricNormal;
        // A bumped or interpolated normal can tip away from the viewer at a
        // grazing angle; pull it back so the view stays above its horizon.
        const f32 nDotV = Dot(n, v);
        if (nDotV < 0.02f)
        {
            n = Normalize(n + v * (0.02f - nDotV));
        }
        const PbrMaterial pbr = ToPbr(surface);
        const Vec3 origin = OffsetRayOrigin(hit.position, ng, 2.0f);
        const f32 limit = bounce > 0 && !sharpChain ? kIndirectClamp : 1.0e9f;

        // --- the sun: a narrow cone, reached only from here ---------------
        {
            Vec3 t;
            Vec3 b;
            const Vec3 toSun = -kSunTravel;
            Basis(toSun, t, b);
            const f32 r = kSunAngularRadius * std::sqrt(rng.Float());
            const f32 phi = 2.0f * kPi * rng.Float();
            const Vec3 l = Normalize(toSun + t * (r * std::cos(phi)) + b * (r * std::sin(phi)));
            const f32 nDotL = Dot(n, l);
            if (nDotL > 0.0f && Dot(ng, l) > 0.0f)
            {
                const f32 visible = Transmittance(context, origin, l, rays);
                if (visible > 0.0f)
                {
                    const Color f = EvaluateGgxBrdf(n, v, l, pbr);
                    const Vec3 lit = Mul(Vec3{f.r, f.g, f.b}, kSunIrradiance) * (nDotL * visible);
                    radiance += ClampRadiance(Mul(throughput, lit), limit);
                }
            }
        }

        // --- the sky: a point on the window, weighed against the BSDF ------
        {
            const Vec3 target{kRoomX0, kWinY0 + (kWinY1 - kWinY0) * rng.Float(),
                              kWinZ0 + (kWinZ1 - kWinZ0) * rng.Float()};
            const Vec3 offset = target - origin;
            const f32 distanceSquared = Dot(offset, offset);
            const Vec3 l = offset * (1.0f / std::sqrt(distanceSquared));
            const f32 nDotL = Dot(n, l);
            if (nDotL > 0.0f && Dot(ng, l) > 0.0f && l.x < -1.0e-4f)
            {
                const f32 pdf = distanceSquared / (kWinArea * -l.x);
                const f32 visible = Transmittance(context, origin, l, rays);
                if (visible > 0.0f)
                {
                    const Color f = EvaluateGgxBrdf(n, v, l, pbr);
                    const f32 bsdfPdf = BsdfPdf(surface, n, v, l);
                    const f32 weight = pdf / (pdf + bsdfPdf);
                    const Vec3 lit =
                        Mul(Vec3{f.r, f.g, f.b}, Sky(l)) * (nDotL * visible * weight / pdf);
                    radiance += ClampRadiance(Mul(throughput, lit), limit);
                }
            }
        }

        // --- continue the path -------------------------------------------
        Vec3 l;
        if (!SampleBsdf(surface, n, v, rng, l) || Dot(ng, l) <= 0.0f)
        {
            break;
        }
        const f32 pdf = BsdfPdf(surface, n, v, l);
        if (!(pdf > 1.0e-8f))
        {
            break;
        }
        const Color f = EvaluateGgxBrdf(n, v, l, pbr);
        throughput = Mul(throughput, Vec3{f.r, f.g, f.b}) * (Dot(n, l) / pdf);
        if (!Finite(throughput) || MaxComponent(throughput) <= 0.0f)
        {
            break;
        }
        // A polished metal still shows the room; anything rougher does not.
        const bool mirrorLike = surface.metallic >= 1.0f && surface.roughness <= 0.08f;
        sharpChain = sharpChain && mirrorLike;
        lastWasGlass = false;
        lastPdf = pdf;
        ray.origin = origin;
        ray.direction = l;
        ++bounce;

        if (bounce >= 3)
        {
            const f32 survive = std::min(0.95f, MaxComponent(throughput));
            if (rng.Float() >= survive)
            {
                break;
            }
            throughput *= 1.0f / survive;
        }
    }
    return Finite(radiance) ? radiance : Vec3{0.0f};
}

f32 Tent(f32 u) noexcept
{
    const f32 r = 2.0f * u;
    return r < 1.0f ? std::sqrt(r) - 1.0f : 1.0f - std::sqrt(2.0f - r);
}

void RenderRow(void* userData, u32 row) noexcept
{
    auto& context = *static_cast<RenderContext*>(userData);
    const LensCamera& camera = context.camera;
    const i32 y = static_cast<i32>(row);
    u64 rays = 0;
    for (i32 x = 0; x < context.width; ++x)
    {
        Rng rng;
        rng.state = (static_cast<u64>(HashU(static_cast<u32>(x + y * context.width))) << 32) ^
                    (static_cast<u64>(context.pass + 1U) * 0x9E3779B97F4A7C15ULL);
        rng.Next();
        Vec3 sum{0.0f};
        for (u32 sample = 0; sample < context.samplesPerPass; ++sample)
        {
            const f32 px = static_cast<f32>(x) + 0.5f + Tent(rng.Float());
            const f32 py = static_cast<f32>(y) + 0.5f + Tent(rng.Float());
            const f32 sx = (2.0f * px / static_cast<f32>(context.width) - 1.0f) * camera.tanHalfX;
            const f32 sy = (1.0f - 2.0f * py / static_cast<f32>(context.height)) * camera.tanHalfY;
            const Vec3 pinhole = Normalize(camera.forward + camera.right * sx + camera.up * sy);
            const Vec3 focus =
                camera.eye + pinhole * (camera.focusDistance / Dot(pinhole, camera.forward));
            // Concentric disc sample of the aperture.
            const f32 a = 2.0f * rng.Float() - 1.0f;
            const f32 b = 2.0f * rng.Float() - 1.0f;
            f32 lensX = 0.0f;
            f32 lensY = 0.0f;
            if (a != 0.0f || b != 0.0f)
            {
                const bool wide = std::fabs(a) > std::fabs(b);
                const f32 radius = wide ? a : b;
                const f32 theta =
                    wide ? (kPi / 4.0f) * (b / a) : (kPi / 2.0f) - (kPi / 4.0f) * (a / b);
                lensX = radius * std::cos(theta) * camera.lensRadius;
                lensY = radius * std::sin(theta) * camera.lensRadius;
            }
            RayDesc ray{};
            ray.origin = camera.eye + camera.right * lensX + camera.up * lensY;
            ray.direction = Normalize(focus - ray.origin);
            sum += TracePath(context, ray, rng, rays);
        }
        f32* pixel =
            context.accumulation +
            (static_cast<usize>(y) * static_cast<usize>(context.width) + static_cast<usize>(x)) *
                3U;
        pixel[0] += sum.x;
        pixel[1] += sum.y;
        pixel[2] += sum.z;
    }
    context.rayCounts[row] += rays;
}

// -----------------------------------------------------------------------
// Output
// -----------------------------------------------------------------------

bool WriteBmp(const char* path, const Framebuffer& image)
{
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr)
    {
        return false;
    }
    const u32 width = static_cast<u32>(image.Width());
    const u32 height = static_cast<u32>(image.Height());
    const u32 rowBytes = (width * 3U + 3U) & ~3U;
    const u32 dataBytes = rowBytes * height;
    u8 header[54] = {};
    const auto put32 = [&header](u32 offset, u32 value)
    {
        header[offset] = static_cast<u8>(value);
        header[offset + 1] = static_cast<u8>(value >> 8);
        header[offset + 2] = static_cast<u8>(value >> 16);
        header[offset + 3] = static_cast<u8>(value >> 24);
    };
    header[0] = 'B';
    header[1] = 'M';
    put32(2, 54U + dataBytes);
    put32(10, 54U);
    put32(14, 40U);
    put32(18, width);
    put32(22, height);
    header[26] = 1;
    header[28] = 24;
    put32(34, dataBytes);
    bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header);
    u8* row = static_cast<u8*>(std::malloc(rowBytes));
    if (row == nullptr)
    {
        std::fclose(file);
        return false;
    }
    for (u32 index = 0; index < rowBytes; ++index)
    {
        row[index] = 0;
    }
    for (u32 y = 0; y < height && ok; ++y)
    {
        const i32 sourceY = static_cast<i32>(height - 1U - y);
        for (u32 x = 0; x < width; ++x)
        {
            const Color color = image.GetPixel(static_cast<i32>(x), sourceY);
            row[x * 3U + 0U] = EncodeSrgb8(color.b);
            row[x * 3U + 1U] = EncodeSrgb8(color.g);
            row[x * 3U + 2U] = EncodeSrgb8(color.r);
        }
        ok = std::fwrite(row, 1, rowBytes, file) == rowBytes;
    }
    std::free(row);
    return std::fclose(file) == 0 && ok;
}

// -----------------------------------------------------------------------
// Scene construction
// -----------------------------------------------------------------------

void BuildRoom(Mesh& plaster, Mesh& wood, Mesh& frame)
{
    const f32 x0 = kRoomX0;
    const f32 x1 = kRoomX1;
    const f32 z0 = kRoomZ0;
    const f32 z1 = kRoomZ1;
    const f32 y1 = kRoomY1;

    // The counter top doubles as the floor of the light transport.
    Quad(wood, Vec3{x0, 0.0f, z0}, Vec3{x1, 0.0f, z0}, Vec3{x1, 0.0f, z1}, Vec3{x0, 0.0f, z1},
         Vec3{0.0f, 1.0f, 0.0f});

    Quad(plaster, Vec3{x0, 0.0f, z0}, Vec3{x1, 0.0f, z0}, Vec3{x1, y1, z0}, Vec3{x0, y1, z0},
         Vec3{0.0f, 0.0f, 1.0f});
    Quad(plaster, Vec3{x0, 0.0f, z1}, Vec3{x1, 0.0f, z1}, Vec3{x1, y1, z1}, Vec3{x0, y1, z1},
         Vec3{0.0f, 0.0f, -1.0f});
    Quad(plaster, Vec3{x1, 0.0f, z0}, Vec3{x1, 0.0f, z1}, Vec3{x1, y1, z1}, Vec3{x1, y1, z0},
         Vec3{-1.0f, 0.0f, 0.0f});
    Quad(plaster, Vec3{x0, y1, z0}, Vec3{x1, y1, z0}, Vec3{x1, y1, z1}, Vec3{x0, y1, z1},
         Vec3{0.0f, -1.0f, 0.0f});

    // The left wall, in four pieces around the window.
    const Vec3 in{1.0f, 0.0f, 0.0f};
    Quad(plaster, Vec3{x0, 0.0f, z0}, Vec3{x0, 0.0f, z1}, Vec3{x0, kWinY0, z1},
         Vec3{x0, kWinY0, z0}, in);
    Quad(plaster, Vec3{x0, kWinY1, z0}, Vec3{x0, kWinY1, z1}, Vec3{x0, y1, z1}, Vec3{x0, y1, z0},
         in);
    Quad(plaster, Vec3{x0, kWinY0, z0}, Vec3{x0, kWinY0, kWinZ0}, Vec3{x0, kWinY1, kWinZ0},
         Vec3{x0, kWinY1, z0}, in);
    Quad(plaster, Vec3{x0, kWinY0, kWinZ1}, Vec3{x0, kWinY0, z1}, Vec3{x0, kWinY1, z1},
         Vec3{x0, kWinY1, kWinZ1}, in);

    // The reveal: the thickness of the wall around the opening.
    const f32 xo = x0 - kWallThickness;
    Quad(plaster, Vec3{xo, kWinY0, kWinZ0}, Vec3{x0, kWinY0, kWinZ0}, Vec3{x0, kWinY0, kWinZ1},
         Vec3{xo, kWinY0, kWinZ1}, Vec3{0.0f, 1.0f, 0.0f});
    Quad(plaster, Vec3{xo, kWinY1, kWinZ0}, Vec3{x0, kWinY1, kWinZ0}, Vec3{x0, kWinY1, kWinZ1},
         Vec3{xo, kWinY1, kWinZ1}, Vec3{0.0f, -1.0f, 0.0f});
    Quad(plaster, Vec3{xo, kWinY0, kWinZ0}, Vec3{x0, kWinY0, kWinZ0}, Vec3{x0, kWinY1, kWinZ0},
         Vec3{xo, kWinY1, kWinZ0}, Vec3{0.0f, 0.0f, 1.0f});
    Quad(plaster, Vec3{xo, kWinY0, kWinZ1}, Vec3{x0, kWinY0, kWinZ1}, Vec3{x0, kWinY1, kWinZ1},
         Vec3{xo, kWinY1, kWinZ1}, Vec3{0.0f, 0.0f, -1.0f});

    // The sash: a border and a cross of glazing bars, set back in the reveal.
    const f32 fx0 = x0 - 0.115f;
    const f32 fx1 = x0 - 0.075f;
    const f32 border = 0.045f;
    const f32 bar = 0.016f;
    Box(frame, Vec3{fx0, kWinY0, kWinZ0}, Vec3{fx1, kWinY0 + border, kWinZ1});
    Box(frame, Vec3{fx0, kWinY1 - border, kWinZ0}, Vec3{fx1, kWinY1, kWinZ1});
    Box(frame, Vec3{fx0, kWinY0, kWinZ0}, Vec3{fx1, kWinY1, kWinZ0 + border});
    Box(frame, Vec3{fx0, kWinY0, kWinZ1 - border}, Vec3{fx1, kWinY1, kWinZ1});
    const f32 third = (kWinZ1 - kWinZ0) / 3.0f;
    for (u32 index = 1; index <= 2; ++index)
    {
        const f32 z = kWinZ0 + third * static_cast<f32>(index);
        Box(frame, Vec3{fx0, kWinY0, z - bar}, Vec3{fx1, kWinY1, z + bar});
    }
    const f32 mid = kWinY0 + (kWinY1 - kWinY0) * 0.52f;
    Box(frame, Vec3{fx0, mid - bar, kWinZ0}, Vec3{fx1, mid + bar, kWinZ1});
}

void BuildVase(Mesh& mesh, const Vec3& base)
{
    Profile p;
    p.To(0.0f, 0.0f);
    p.To(0.046f, 0.0f);
    p.Curve(Vec2{0.050f, 0.000f}, Vec2{0.052f, 0.002f}, Vec2{0.054f, 0.006f}, 6);
    p.Curve(Vec2{0.108f, 0.045f}, Vec2{0.122f, 0.175f}, Vec2{0.060f, 0.245f}, 36);
    p.Curve(Vec2{0.036f, 0.272f}, Vec2{0.030f, 0.305f}, Vec2{0.044f, 0.338f}, 24);
    p.Curve(Vec2{0.046f, 0.342f}, Vec2{0.042f, 0.345f}, Vec2{0.039f, 0.341f}, 8);
    p.Curve(Vec2{0.026f, 0.305f}, Vec2{0.031f, 0.275f}, Vec2{0.052f, 0.245f}, 16);
    p.To(0.0f, 0.170f);
    Lathe(mesh, base, p);
}

void BuildBowl(Mesh& mesh, const Vec3& base)
{
    Profile p;
    p.To(0.0f, 0.0f);
    p.To(0.050f, 0.0f);
    p.Curve(Vec2{0.110f, 0.004f}, Vec2{0.162f, 0.040f}, Vec2{0.170f, 0.083f}, 32);
    p.Curve(Vec2{0.171f, 0.087f}, Vec2{0.166f, 0.088f}, Vec2{0.165f, 0.084f}, 8);
    p.Curve(Vec2{0.155f, 0.042f}, Vec2{0.105f, 0.011f}, Vec2{0.050f, 0.008f}, 32);
    p.To(0.0f, 0.008f);
    Lathe(mesh, base, p, 128);
}

void BuildWineGlass(Mesh& mesh, const Vec3& base)
{
    Profile p;
    p.To(0.0f, 0.0f);
    p.To(0.0355f, 0.0f);
    p.Curve(Vec2{0.0368f, 0.0003f}, Vec2{0.0368f, 0.0022f}, Vec2{0.0355f, 0.0026f}, 6);
    p.Curve(Vec2{0.0200f, 0.0042f}, Vec2{0.0058f, 0.0065f}, Vec2{0.0044f, 0.0220f}, 20);
    p.To(0.0042f, 0.0850f);
    p.Curve(Vec2{0.0060f, 0.0985f}, Vec2{0.0400f, 0.0990f}, Vec2{0.0430f, 0.1350f}, 28);
    p.Curve(Vec2{0.0450f, 0.1600f}, Vec2{0.0400f, 0.1850f}, Vec2{0.0350f, 0.2050f}, 22);
    p.Curve(Vec2{0.0349f, 0.2058f}, Vec2{0.0340f, 0.2058f}, Vec2{0.0339f, 0.2050f}, 6);
    p.Curve(Vec2{0.0389f, 0.1850f}, Vec2{0.0439f, 0.1600f}, Vec2{0.0419f, 0.1350f}, 22);
    p.Curve(Vec2{0.0390f, 0.1010f}, Vec2{0.0080f, 0.0995f}, Vec2{0.0f, 0.0945f}, 28);
    Lathe(mesh, base, p, 128);
}

void BuildCup(Mesh& mesh, const Vec3& base)
{
    Profile p;
    p.To(0.0f, 0.0f);
    p.To(0.0385f, 0.0f);
    p.Curve(Vec2{0.0400f, 0.0f}, Vec2{0.0410f, 0.001f}, Vec2{0.0412f, 0.003f}, 6);
    p.To(0.0460f, 0.103f);
    p.Curve(Vec2{0.0462f, 0.1050f}, Vec2{0.0440f, 0.1052f}, Vec2{0.0438f, 0.103f}, 8);
    p.To(0.0392f, 0.006f);
    p.To(0.0f, 0.006f);
    Lathe(mesh, base, p);
}

void BuildOrange(Mesh& fruit, Mesh& stems, const Vec3& center, f32 radius, const Vec3& axis)
{
    Sphere(fruit, center, radius);
    const Vec3 up = Normalize(axis);
    Sphere(stems, center + up * (radius - 0.0012f), 0.0042f, 16, 10);
}

}  // namespace

int main(int argc, char** argv)
{
    const char* directory = argc > 1 ? argv[1] : "";
    const i32 width = argc > 2 ? std::atoi(argv[2]) : 1280;
    const i32 height = argc > 3 ? std::atoi(argv[3]) : 720;
    const u32 totalSamples = argc > 4 ? static_cast<u32>(std::atoi(argv[4])) : 64U;
    const u32 samplesPerPass = argc > 5 ? static_cast<u32>(std::atoi(argv[5])) : 8U;
    if (width < 16 || height < 16 || totalSamples == 0 || samplesPerPass == 0)
    {
        std::fprintf(stderr, "usage: %s [directory] [width] [height] [samples] [per-pass]\n",
                     argv[0]);
        return 1;
    }

    HeapAllocator heap;

    // ---------------------------------------------------------------- meshes
    Mesh meshes[kMatCount] = {Mesh{heap}, Mesh{heap}, Mesh{heap}, Mesh{heap}, Mesh{heap},
                              Mesh{heap}, Mesh{heap}, Mesh{heap}, Mesh{heap}, Mesh{heap}};
    BuildRoom(meshes[kMatPlaster], meshes[kMatWood], meshes[kMatFrame]);
    BuildVase(meshes[kMatVase], Vec3{-0.37f, 0.0f, -0.40f});

    const Vec3 bowl{0.20f, 0.0f, -0.16f};
    BuildBowl(meshes[kMatBowl], bowl);
    constexpr f32 kOrange = 0.040f;
    constexpr f32 kRing = 0.050f;
    for (u32 index = 0; index < 3; ++index)
    {
        const f32 angle = 0.55f + static_cast<f32>(index) * (2.0f * kPi / 3.0f);
        BuildOrange(meshes[kMatOrange], meshes[kMatStem],
                    bowl + Vec3{kRing * std::cos(angle), 0.008f + kOrange, kRing * std::sin(angle)},
                    kOrange, Vec3{std::cos(angle * 2.3f), 0.55f, std::sin(angle * 1.7f + 1.0f)});
    }
    BuildOrange(meshes[kMatOrange], meshes[kMatStem],
                bowl + Vec3{0.0f, 0.008f + kOrange + 0.0624f, 0.0f}, kOrange,
                Vec3{0.35f, 0.80f, 0.55f});
    BuildOrange(meshes[kMatOrange], meshes[kMatStem], Vec3{-0.035f, 0.042f, 0.215f}, 0.042f,
                Vec3{-0.50f, 0.45f, 0.75f});

    BuildWineGlass(meshes[kMatGlass], Vec3{-0.215f, 0.0f, 0.085f});
    BuildCup(meshes[kMatCopper], Vec3{0.535f, 0.0f, -0.47f});
    Sphere(meshes[kMatSteel], Vec3{0.395f, 0.024f, 0.300f}, 0.024f);
    Sphere(meshes[kMatSteel], Vec3{0.452f, 0.016f, 0.262f}, 0.016f, 56, 36);
    Sphere(meshes[kMatSteel], Vec3{0.330f, 0.016f, 0.338f}, 0.016f, 56, 36);
    if (gMeshFailed)
    {
        std::fprintf(stderr, "failed to build the scene\n");
        return 1;
    }

    // ------------------------------------------------------------- materials
    SceneMaterial materials[kMatCount]{};
    materials[kMatPlaster] = SceneMaterial{Vec3{0.800f, 0.780f, 0.740f}, 0.0f, 0.92f, false};
    materials[kMatWood] = SceneMaterial{Vec3{0.300f, 0.180f, 0.090f}, 0.0f, 0.35f, false};
    materials[kMatFrame] = SceneMaterial{Vec3{0.860f, 0.850f, 0.830f}, 0.0f, 0.40f, false};
    materials[kMatVase] = SceneMaterial{Vec3{0.030f, 0.215f, 0.250f}, 0.0f, 0.07f, false};
    materials[kMatBowl] = SceneMaterial{Vec3{0.880f, 0.870f, 0.840f}, 0.0f, 0.14f, false};
    materials[kMatOrange] = SceneMaterial{Vec3{0.930f, 0.360f, 0.030f}, 0.0f, 0.36f, false};
    materials[kMatStem] = SceneMaterial{Vec3{0.110f, 0.150f, 0.045f}, 0.0f, 0.70f, false};
    materials[kMatCopper] = SceneMaterial{Vec3{0.955f, 0.637f, 0.538f}, 1.0f, 0.22f, false};
    materials[kMatSteel] = SceneMaterial{Vec3{0.770f, 0.780f, 0.780f}, 1.0f, 0.045f, false};
    materials[kMatGlass] = SceneMaterial{Vec3{1.0f, 1.0f, 1.0f}, 0.0f, 0.0f, true};

    // ------------------------------------------- acceleration structures
    BottomLevelAccelerationStructure blases[kMatCount];
    RayInstanceDesc instances[kMatCount]{};
    usize triangles = 0;
    for (u32 index = 0; index < kMatCount; ++index)
    {
        AccelerationStructureBuildDesc desc{};
        desc.vertices = Span<const VertexInput>{meshes[index].Data(), meshes[index].Size()};
        auto level = BottomLevelAccelerationStructure::Build(desc, heap);
        if (!level)
        {
            std::fprintf(stderr, "BVH build failed for material %u: %s\n", index,
                         level.Error().message);
            return 1;
        }
        blases[index] = std::move(level).Value();
        instances[index].blas = &blases[index];
        instances[index].instanceId = index;
        instances[index].mask = materials[index].glass ? kMaskGlass : kMaskOpaque;
        triangles += meshes[index].Size() / 3;
    }
    auto topLevel = TopLevelAccelerationStructure::Build(
        Span<const RayInstanceDesc>{instances, kMatCount}, heap);
    if (!topLevel)
    {
        std::fprintf(stderr, "top-level BVH build failed: %s\n", topLevel.Error().message);
        return 1;
    }
    const TopLevelAccelerationStructure tlas = std::move(topLevel).Value();

    // ---------------------------------------------------------------- camera
    RenderContext context{};
    context.scene = &tlas;
    context.materials = materials;
    context.width = width;
    context.height = height;
    context.samplesPerPass = samplesPerPass;
    {
        const Vec3 eye{0.300f, 0.455f, 1.300f};
        const Vec3 target{0.030f, 0.100f, -0.120f};
        const Vec3 focusOn{0.200f, 0.085f, -0.110f};
        constexpr f32 kFovY = 0.530f;
        constexpr f32 kFocalLength = 0.012f / 0.2713f;  // 24 mm sensor height at this FOV.
        constexpr f32 kFStop = 2.4f;
        LensCamera& camera = context.camera;
        camera.eye = eye;
        camera.forward = Normalize(target - eye);
        camera.right = Normalize(Cross(camera.forward, Vec3{0.0f, 1.0f, 0.0f}));
        camera.up = Cross(camera.right, camera.forward);
        camera.tanHalfY = std::tan(kFovY * 0.5f);
        camera.tanHalfX = camera.tanHalfY * static_cast<f32>(width) / static_cast<f32>(height);
        camera.lensRadius = kFocalLength / (2.0f * kFStop);
        camera.focusDistance = Dot(focusOn - eye, camera.forward);
    }

    const usize pixelCount = static_cast<usize>(width) * static_cast<usize>(height);
    context.accumulation =
        static_cast<f32*>(heap.Allocate(pixelCount * 3U * sizeof(f32), alignof(f32)));
    context.rayCounts =
        static_cast<u64*>(heap.Allocate(static_cast<usize>(height) * sizeof(u64), alignof(u64)));
    if (context.accumulation == nullptr || context.rayCounts == nullptr)
    {
        std::fprintf(stderr, "failed to allocate the accumulation buffer\n");
        return 1;
    }
    for (usize index = 0; index < pixelCount * 3U; ++index)
    {
        context.accumulation[index] = 0.0f;
    }
    for (i32 row = 0; row < height; ++row)
    {
        context.rayCounts[row] = 0;
    }

    cyber::jobs::JobSystem::Desc jobDesc{};
    auto jobsResult = cyber::jobs::JobSystem::Create(jobDesc, heap);
    cyber::jobs::JobSystem* jobs = jobsResult.IsOk() ? &jobsResult.Value() : nullptr;

    // ------------------------------------------------------------------ post
    FramebufferDesc imageDesc{};
    imageDesc.width = width;
    imageDesc.height = height;
    imageDesc.format = PixelFormat::RGBA32F;
    auto hdrCreated = Framebuffer::Create(imageDesc, heap);
    auto ldrCreated = Framebuffer::Create(imageDesc, heap);
    auto stackCreated = PostProcessStack::Create(width, height, heap);
    if (!hdrCreated || !ldrCreated || !stackCreated)
    {
        std::fprintf(stderr, "failed to allocate the output images\n");
        return 1;
    }
    Framebuffer hdr = std::move(hdrCreated).Value();
    Framebuffer ldr = std::move(ldrCreated).Value();
    PostProcessStack stack = std::move(stackCreated).Value();

    ColorGradeSettings gradeSettings{};
    gradeSettings.contrast = 1.06f;
    gradeSettings.saturation = 1.05f;
    gradeSettings.temperature = 0.03f;
    auto lutCreated = ColorGradeLut::Bake(gradeSettings, kDefaultColorGradeLutSize, heap);
    if (!lutCreated)
    {
        std::fprintf(stderr, "failed to bake the grading table\n");
        return 1;
    }
    const ColorGradeLut lut = std::move(lutCreated).Value();

    PostProcessSettings post{};
    post.enableAmbientOcclusion = false;
    post.enableDepthOfField = false;
    post.enableMotionBlur = false;
    post.enableBloom = true;
    post.enableExposure = true;
    post.enableToneMap = true;
    post.enableColorGrade = true;
    post.exposure.mode = ExposureMode::Manual;
    post.exposure.manualEv = argc > 6 ? static_cast<f32>(std::atof(argv[6])) : 0.0f;
    post.colorGradeLut = &lut;
    post.bloom.threshold = 2.2f;
    post.bloom.intensity = 0.045f;
    post.bloom.scatter = 0.68f;
    post.useJobs = true;
    PostProcessView postView{};

    char ppmPath[512];
    char bmpPath[512];
    // Join with a separator unless the directory is empty or already ends in one.
    const std::size_t dirLength = std::strlen(directory);
    const char* separator =
        dirLength == 0 || directory[dirLength - 1] == '/' || directory[dirLength - 1] == '\\' ? ""
                                                                                              : "/";
    std::snprintf(ppmPath, sizeof(ppmPath), "%s%sstill_life.ppm", directory, separator);
    std::snprintf(bmpPath, sizeof(bmpPath), "%s%sstill_life.bmp", directory, separator);

    std::printf("%zu triangles, BVH %zu bytes, %dx%d, %u samples per pixel in passes of %u\n",
                triangles, tlas.DataSizeBytes(), width, height, totalSamples, samplesPerPass);

    // ---------------------------------------------------------------- render
    const auto start = std::chrono::steady_clock::now();
    u32 done = 0;
    bool ok = true;
    while (done < totalSamples && ok)
    {
        context.samplesPerPass = std::min(samplesPerPass, totalSamples - done);
        if (jobs != nullptr)
        {
            jobs->ParallelFor(static_cast<u32>(height), 1, &RenderRow, &context);
        }
        else
        {
            for (i32 row = 0; row < height; ++row)
            {
                RenderRow(&context, static_cast<u32>(row));
            }
        }
        done += context.samplesPerPass;
        ++context.pass;

        const f32 scale = 1.0f / static_cast<f32>(done);
        for (i32 y = 0; y < height; ++y)
        {
            for (i32 x = 0; x < width; ++x)
            {
                const f32* pixel =
                    context.accumulation +
                    (static_cast<usize>(y) * static_cast<usize>(width) + static_cast<usize>(x)) *
                        3U;
                hdr.SetPixel(x, y,
                             Color{pixel[0] * scale, pixel[1] * scale, pixel[2] * scale, 1.0f});
            }
        }
        PostProcessInputs inputs{};
        inputs.color = &hdr;
        stack.Exposure() = ExposureState{};
        PostProcessTimings timings{};
        ok = stack.Execute(inputs, ldr, post, postView, 1.0f / 60.0f, jobs, &timings).IsOk();

        ImageWriteDesc writeDesc{};
        writeDesc.format = ImageFormat::Ppm;
        writeDesc.encodeSrgb = true;
        ok = ok && WriteImage(ppmPath, ldr, heap, writeDesc).IsOk() && WriteBmp(bmpPath, ldr);

        u64 rays = 0;
        for (i32 row = 0; row < height; ++row)
        {
            rays += context.rayCounts[row];
        }
        const f64 seconds =
            std::chrono::duration<f64>(std::chrono::steady_clock::now() - start).count();
        std::printf("  %4u / %u spp   %7.1f s   %.2f M rays/s   exposure %+.2f EV\n", done,
                    totalSamples, seconds, static_cast<f64>(rays) / seconds * 1.0e-6,
                    static_cast<f64>(timings.exposureEv));
        std::fflush(stdout);
    }

    if (jobs != nullptr)
    {
        jobs->Shutdown();
    }
    if (!ok)
    {
        std::fprintf(stderr, "failed to finish or write the frame\n");
        return 1;
    }
    std::printf("wrote %s and %s\n", ppmPath, bmpPath);
    return 0;
}
