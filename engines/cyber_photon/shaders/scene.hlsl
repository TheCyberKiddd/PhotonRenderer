// Photon -- the scene as the ray tracer sees it: intersection, the object BVH,
// the sky, procedural materials with filtered level of detail, the BSDF, and
// the deterministic shading of surfaces seen in mirrors, through glass and by
// the probes. Every pass that traces rays includes it.

#include "common.hlsl"
#include "probes.hlsl"

StructuredBuffer<Object> Objects : register(t0, space0);
StructuredBuffer<Light> Lights : register(t1, space0);
StructuredBuffer<float4> SkyLut : register(t2, space0);

// --------------------------------------------------------------------------
// Intersection
// --------------------------------------------------------------------------

float3 ToLocalPoint(Object o, float3 p)
{
    float4 h = float4(p, 1.0);
    return float3(dot(o.inv0, h), dot(o.inv1, h), dot(o.inv2, h));
}

float3 NormalToWorld(Object o, float3 n)
{
    return normalize(o.inv0.xyz * n.x + o.inv1.xyz * n.y + o.inv2.xyz * n.z);
}

bool HitBound(float4 bound, float3 ro, float3 rd, float tMax)
{
    if (bound.w < 0.0)
        return true;
    float3 oc = ro - bound.xyz;
    float b = dot(oc, rd);
    float c = dot(oc, oc) - bound.w * bound.w;
    if (c > 0.0 && b > 0.0)
        return false;
    float disc = b * b - c;
    if (disc < 0.0)
        return false;
    return -b - sqrt(disc) < tMax;
}

// Intersects one object in its own space. `t` is the world-space distance
// because the local direction is the unnormalised transform of a unit ray.
bool IntersectLocal(uint shape, float3 o, float3 d, float tMax, out float t, out float3 n)
{
    t = FAR_T;
    n = float3(0.0, 1.0, 0.0);
    if (shape == SHAPE_SPHERE)
    {
        float a = dot(d, d);
        float b = dot(o, d);
        float c = dot(o, o) - 1.0;
        float disc = b * b - a * c;
        if (disc < 0.0)
            return false;
        float s = sqrt(disc);
        float t0 = (-b - s) / a;
        float t1 = (-b + s) / a;
        t = t0 > RAY_EPS ? t0 : t1;
        if (t <= RAY_EPS || t >= tMax)
            return false;
        n = o + d * t;
        return true;
    }
    if (shape == SHAPE_BOX)
    {
        float3 inv = 1.0 / d;
        float3 ta = (-1.0 - o) * inv;
        float3 tb = (1.0 - o) * inv;
        float3 tn = min(ta, tb);
        float3 tf = max(ta, tb);
        float tNear = max(max(tn.x, tn.y), tn.z);
        float tFar = min(min(tf.x, tf.y), tf.z);
        if (tFar < tNear || tFar <= RAY_EPS)
            return false;
        t = tNear > RAY_EPS ? tNear : tFar;
        if (t >= tMax)
            return false;
        float3 p = o + d * t;
        float3 ap = abs(p);
        if (ap.x >= ap.y && ap.x >= ap.z)
            n = float3(sign(p.x), 0.0, 0.0);
        else if (ap.y >= ap.z)
            n = float3(0.0, sign(p.y), 0.0);
        else
            n = float3(0.0, 0.0, sign(p.z));
        return true;
    }
    if (shape == SHAPE_PLANE)
    {
        // One-sided, like a landscape or floor in Unreal: seen from below
        // (the camera flown under the map) the ground is not there, and the
        // scene and sky show through instead of its unlit underside.
        if (d.y > -1.0e-9)
            return false;
        t = -o.y / d.y;
        if (t <= RAY_EPS || t >= tMax)
            return false;
        n = float3(0.0, 1.0, 0.0);
        return true;
    }
    // Capped cylinder: radius 1 around local y, height -1..1.
    bool found = false;
    float a = d.x * d.x + d.z * d.z;
    if (a > 1.0e-12)
    {
        float b = o.x * d.x + o.z * d.z;
        float c = o.x * o.x + o.z * o.z - 1.0;
        float disc = b * b - a * c;
        if (disc >= 0.0)
        {
            float s = sqrt(disc);
            float t0 = (-b - s) / a;
            float t1 = (-b + s) / a;
            float y0 = o.y + d.y * t0;
            float y1 = o.y + d.y * t1;
            if (t0 > RAY_EPS && t0 < tMax && abs(y0) <= 1.0)
            {
                t = t0;
                n = float3(o.x + d.x * t0, 0.0, o.z + d.z * t0);
                found = true;
            }
            else if (t1 > RAY_EPS && t1 < tMax && abs(y1) <= 1.0)
            {
                t = t1;
                n = float3(o.x + d.x * t1, 0.0, o.z + d.z * t1);
                found = true;
            }
        }
    }
    if (abs(d.y) > 1.0e-9)
    {
        [unroll] for (int capIndex = 0; capIndex < 2; ++capIndex)
        {
            float capY = capIndex == 0 ? 1.0 : -1.0;
            float tc = (capY - o.y) / d.y;
            float2 q = o.xz + d.xz * tc;
            if (tc > RAY_EPS && tc < min(t, tMax) && dot(q, q) <= 1.0)
            {
                t = tc;
                n = float3(0.0, capY, 0.0);
                found = true;
            }
        }
    }
    return found;
}

// The local normal of a shape at a local point on its surface: lets the
// lighting pass rebuild the geometric normal from the G-buffer's depth alone.
float3 LocalNormalAt(uint shape, float3 lp)
{
    if (shape == SHAPE_SPHERE)
        return lp;
    if (shape == SHAPE_PLANE)
        return float3(0.0, 1.0, 0.0);
    if (shape == SHAPE_BOX)
    {
        float3 ap = abs(lp);
        if (ap.x >= ap.y && ap.x >= ap.z)
            return float3(sign(lp.x), 0.0, 0.0);
        if (ap.y >= ap.z)
            return float3(0.0, sign(lp.y), 0.0);
        return float3(0.0, 0.0, sign(lp.z));
    }
    return abs(lp.y) > length(lp.xz) ? float3(0.0, sign(lp.y), 0.0) : float3(lp.x, 0.0, lp.z);
}

struct Hit
{
    float t;
    float3 nLocal;
    uint obj;
};

// Object BVH, rebuilt on the CPU every frame because the engine may move
// anything. It is flattened in depth-first order with skip links, so traversal
// needs no stack: a hit node continues to the next node (its first child), a
// missed node or a finished leaf jumps to its skip link. No per-ray array means
// nothing spills to scratch memory, which matters a lot on integrated GPUs.
// Leaves hold a contiguous range of objects (the object buffer is uploaded in
// leaf order). Unbounded shapes (planes) come first and are always tested.
struct BvhNode
{
    float4 minFirst;   // xyz bounds min, w (as uint) first object of a leaf
    float4 maxLinks;   // xyz bounds max, w (as uint) skip index << 8 | object count
};

StructuredBuffer<BvhNode> Nodes : register(t3, space0);

bool SlabHit(BvhNode n, float3 ro, float3 invD, float tMax)
{
    float3 t0 = (n.minFirst.xyz - ro) * invD;
    float3 t1 = (n.maxLinks.xyz - ro) * invD;
    float3 tn = min(t0, t1);
    float3 tf = max(t0, t1);
    float enter = max(max(tn.x, tn.y), max(tn.z, 0.0));
    float exit = min(min(tf.x, tf.y), min(tf.z, tMax));
    return enter <= exit;
}

float3 SafeInverse(float3 d)
{
    float3 s = float3(d.x >= 0.0 ? 1.0 : -1.0, d.y >= 0.0 ? 1.0 : -1.0, d.z >= 0.0 ? 1.0 : -1.0);
    return 1.0 / (abs(d) > 1.0e-12 ? d : s * 1.0e-12);
}

// Moves a world ray into object `i`'s space, loading only the transform rows.
void LocalRay(uint i, float3 ro, float3 rd, out float3 lo, out float3 ld)
{
    float4 r0 = Objects[i].inv0;
    float4 r1 = Objects[i].inv1;
    float4 r2 = Objects[i].inv2;
    float4 h = float4(ro, 1.0);
    lo = float3(dot(r0, h), dot(r1, h), dot(r2, h));
    ld = float3(dot(r0.xyz, rd), dot(r1.xyz, rd), dot(r2.xyz, rd));
}

void TestClosest(uint i, float3 ro, float3 rd, inout Hit hit)
{
    if (!HitBound(Objects[i].bound, ro, rd, hit.t))
        return;
    float3 lo;
    float3 ld;
    LocalRay(i, ro, rd, lo, ld);
    float t;
    float3 n;
    if (IntersectLocal((uint)Objects[i].shape.x, lo, ld, hit.t, t, n))
    {
        hit.t = t;
        hit.nLocal = n;
        hit.obj = i;
    }
}

Hit TraceClosest(float3 ro, float3 rd)
{
    Hit hit;
    hit.t = FAR_T;
    hit.nLocal = float3(0.0, 1.0, 0.0);
    hit.obj = 0xFFFFFFFFu;
    uint unbounded = Bvh.x;
    [loop] for (uint i = 0; i < unbounded; ++i)
        TestClosest(i, ro, rd, hit);
    float3 invD = SafeInverse(rd);
    uint nodeCount = Bvh.y;
    uint node = 0u;
    [loop] while (node < nodeCount)
    {
        BvhNode n = Nodes[node];
        uint links = asuint(n.maxLinks.w);
        uint count = links & 0xFFu;
        uint skip = links >> 8;
        if (SlabHit(n, ro, invD, hit.t))
        {
            if (count > 0u)
            {
                uint first = asuint(n.minFirst.w);
                [loop] for (uint k = 0u; k < count; ++k)
                    TestClosest(first + k, ro, rd, hit);
                node = skip;
            }
            else
            {
                node = node + 1u;
            }
        }
        else
        {
            node = skip;
        }
    }
    return hit;
}

// Returns false when the object blocks the ray completely.
bool ShadowTest(uint i, float3 ro, float3 rd, float tMax, inout float3 vis)
{
    float2 shape = Objects[i].shape.xy;
    if (((uint)shape.y & OBJ_FLAG_NO_SHADOW) != 0u)
        return true;
    if (!HitBound(Objects[i].bound, ro, rd, tMax))
        return true;
    float3 lo;
    float3 ld;
    LocalRay(i, ro, rd, lo, ld);
    float t;
    float3 n;
    if (IntersectLocal((uint)shape.x, lo, ld, tMax, t, n))
    {
        // Clear glass lets tinted light through: a cheap stand-in for the
        // caustic a full light transport would find.
        if (Objects[i].mat.x > 0.5)
        {
            vis *= Objects[i].baseRough.rgb * 0.85;
            return MaxOf(vis) >= 0.01;
        }
        return false;
    }
    return true;
}

float3 ShadowVisibility(float3 ro, float3 rd, float tMax)
{
    float3 vis = float3(1.0, 1.0, 1.0);
    uint unbounded = Bvh.x;
    [loop] for (uint i = 0; i < unbounded; ++i)
    {
        if (!ShadowTest(i, ro, rd, tMax, vis))
            return float3(0.0, 0.0, 0.0);
    }
    float3 invD = SafeInverse(rd);
    uint nodeCount = Bvh.y;
    uint node = 0u;
    [loop] while (node < nodeCount)
    {
        BvhNode n = Nodes[node];
        uint links = asuint(n.maxLinks.w);
        uint count = links & 0xFFu;
        uint skip = links >> 8;
        if (SlabHit(n, ro, invD, tMax))
        {
            if (count > 0u)
            {
                uint first = asuint(n.minFirst.w);
                [loop] for (uint k = 0u; k < count; ++k)
                {
                    if (!ShadowTest(first + k, ro, rd, tMax, vis))
                        return float3(0.0, 0.0, 0.0);
                }
                node = skip;
            }
            else
            {
                node = node + 1u;
            }
        }
        else
        {
            node = skip;
        }
    }
    return vis;
}

// --------------------------------------------------------------------------
// Sky: a physically based single-scattering atmosphere baked on the CPU into
// a latitude-longitude table whenever the sun moves.
// --------------------------------------------------------------------------

float3 SkyRadiance(float3 d)
{
    uint w = Settings.y;
    uint h = Settings.z;
    // atan2(0, 0) is undefined on GPUs; straight up or down any azimuth will do.
    float u = abs(d.x) + abs(d.z) > 1.0e-7 ? atan2(d.x, -d.z) * (0.5 * INV_PI) + 0.5 : 0.5;
    float v = acos(clamp(d.y, -1.0, 1.0)) * INV_PI;
    float x = u * (float)w - 0.5;
    float y = clamp(v * (float)h - 0.5, 0.0, (float)h - 1.0);
    float fx = floor(x);
    float fy = floor(y);
    float2 f = float2(x - fx, y - fy);
    uint x0 = fx < 0.0 ? w - 1u : min((uint)fx, w - 1u);
    uint x1 = x0 + 1u >= w ? 0u : x0 + 1u;
    uint y0 = (uint)fy;
    uint y1 = min(y0 + 1u, h - 1u);
    float3 a = SkyLut[y0 * w + x0].rgb;
    float3 b = SkyLut[y0 * w + x1].rgb;
    float3 c = SkyLut[y1 * w + x0].rgb;
    float3 e = SkyLut[y1 * w + x1].rgb;
    return lerp(lerp(a, b, f.x), lerp(c, e, f.x), f.y) * SunRadiance.w;
}

// Light the haze scatters towards the eye. As with Unreal's height fog fed by
// its sky atmosphere, the fog takes the colour of the sky at the horizon in
// the ray's direction (so distant ground melts into the sky instead of into a
// grey band), plus a little of the sun's forward-scattered glow.
float3 FogInscatterColor(float3 rd)
{
    float2 flat = float2(rd.x, rd.z);
    float len = length(flat);
    float3 horizon = len > 1.0e-5 ? normalize(float3(flat.x / len, 0.035, flat.y / len)) : float3(0.0, 1.0, 0.0);
    float g = Fog.z;
    float c = dot(rd, SunDir.xyz);
    float phase = (1.0 - g * g) / (4.0 * PI * pow(max(1.0 + g * g - 2.0 * g * c, 1.0e-4), 1.5));
    return SkyRadiance(horizon) + SunIrradiance() * (phase * 0.05);
}

float3 ApplyFog(float3 color, float3 ro, float3 rd, float dist)
{
    if ((Counts.w & FLAG_FOG) == 0u)
        return color;
    float t = FogTransmittance(ro, rd, min(dist, 2000.0));
    return color * t + FogInscatterColor(rd) * (1.0 - t);
}
// What the eye sees straight at the sky: the atmosphere plus the sun disc with
// limb darkening (which makes it read as a sun, not a dot). The disc edge is
// anti-aliased over one pixel's angle.
float3 PrimarySky(float3 rd)
{
    float3 sky = SkyRadiance(rd);
    float c = dot(rd, SunDir.xyz);
    float edge = Footprint.x * 0.7;
    float sinMax = sqrt(max(1.0 - SunDir.w * SunDir.w, 1.0e-8));
    float sinTheta = sqrt(max(1.0 - c * c, 0.0));
    float coverage = c > 0.0 ? saturate((sinMax - sinTheta) / edge + 0.5) : 0.0;
    if (coverage > 0.0)
    {
        float r2 = saturate(sinTheta * sinTheta / (sinMax * sinMax));
        float limb = 1.0 - 0.6 * (1.0 - sqrt(saturate(1.0 - r2)));
        sky += SunRadiance.rgb * (limb * coverage);
    }
    return sky;
}

// --------------------------------------------------------------------------
// Procedural surface detail with filtered level of detail.
//
// Each pattern receives the world-space width of the pixel footprint at the
// hit (a ray cone: distance times the pixel angle, stretched at grazing
// angles). Detail finer than about one footprint is replaced by its average
// instead of being point sampled, the procedural equivalent of mip-mapping:
// distant tiles, veins and grain stop shimmering and stop turning into noise.
// --------------------------------------------------------------------------

float Hash21(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

// Smooth value noise in [0, 1), lattice spacing 1. Baked once on the CPU into a
// tileable 64^3 volume (4 texels per lattice cell, period 16 cells) and read
// with one hardware-filtered sample: about a twentieth of the cost of hashing
// the eight lattice corners per call, which is what made full-resolution
// materials affordable on integrated GPUs.
Texture3D<float> NoiseTex : register(t12, space0);
SamplerState WrapSampler : register(s1, space0);

float Noise3(float3 x)
{
    return NoiseTex.SampleLevel(WrapSampler, x * (1.0 / 16.0) + (0.5 / 64.0), 0.0);
}

// How much of a feature of size `size` survives a footprint `fw` (same units):
// 1 while the feature spans several footprints, 0 once it is smaller than one.
float Detail(float size, float fw)
{
    return saturate(size / max(fw, 1.0e-6) * 0.6 - 0.6);
}

// Fractal noise whose octaves fade to their mean (0.5) once they are finer
// than the footprint `fw` (in the units of `p`). Only the octaves the footprint
// can resolve are evaluated, so a generous octave count costs nothing far
// away and adds ever finer detail as the camera comes closer: the procedural
// equivalent of streaming in higher texture mips up close. (Evaluating every
// octave and fading the fine ones cost 1.2 ms per frame on an HD 530.)
float Fbm(float3 p, int octaves, float fw)
{
    // Octave i (size 0.4926^i) survives while it is larger than the
    // footprint, so the visible count follows from fw directly. The loop runs
    // exactly that many times: neighbouring pixels share the count, so this is
    // not a divergent branch, and faded octaves cost nothing at all.
    int visible = (int)ceil(log2(max(1.0 / max(fw, 1.0e-6), 1.0)) * 0.97872);
    int count = clamp(visible, 0, octaves);
    float sum = 0.0;
    float amp = 0.5;
    float size = 1.0;
    [loop] for (int i = 0; i < count; ++i)
    {
        float keep = Detail(size, fw);
        sum += amp * lerp(0.5, Noise3(p), keep);
        p = p * 2.03 + float3(1.7, 9.2, 3.1);
        amp *= 0.5;
        size *= 0.4926;
    }
    // The faded octaves contribute their mean: 0.5 * (sum of their weights).
    return sum + amp * (1.0 - exp2((float)(count - octaves)));
}


struct Surf
{
    float3 p;
    float3 n;      // shading normal, facing the incoming ray
    float3 ng;     // geometric normal, facing the incoming ray
    float3 albedo;
    float rough;
    float metal;
    float3 emit;
    float trans;
    float ior;
    float specScale;
    bool front;
    uint obj;
};

// Micro relief: tilts the shading normal by the gradient of the height field
// Fbm(p * freq), a surface's pores, grain and unevenness. `slope` is the
// typical tilt it gives; it fades out once the relief's coarsest features
// (1 / freq metres) are smaller than the footprint, so far surfaces pay
// nothing and stay free of sparkle, and only close surfaces gain relief.
void MicroBump(inout Surf s, float3 p, float freq, int octaves, float fw, float slope)
{
    // Relief is a close-range detail: it starts once its third octave (a
    // quarter of the coarsest size) can be resolved, so surfaces a few
    // metres away and beyond skip it entirely.
    float keep = Detail(0.25 / freq, fw * 2.0);
    if (keep <= 0.0)
        return;
    float3 t;
    float3 b;
    Basis(s.n, t, b);
    // Differences over about one footprint: finer relief could not show. One
    // loop takes the three height samples per octave together.
    float e = max(fw, 0.02 / freq);
    float fwq = fw * freq;
    float3 q0 = p * freq;
    float3 dx = t * (e * freq);
    float3 dy = b * (e * freq);
    float2 grad = float2(0.0, 0.0);
    float amp = 0.5;
    float size = 1.0;
    // Only the octaves the footprint can resolve (see Fbm).
    int visible = (int)ceil(log2(max(1.0 / max(fwq, 1.0e-6), 1.0)) * 0.97872);
    int count = clamp(visible, 0, octaves);
    [loop] for (int i = 0; i < count; ++i)
    {
        float k = Detail(size, fwq);
        float h0 = Noise3(q0);
        grad += float2(Noise3(q0 + dx) - h0, Noise3(q0 + dy) - h0) * (amp * k);
        q0 = q0 * 2.03 + float3(1.7, 9.2, 3.1);
        dx *= 2.03;
        dy *= 2.03;
        amp *= 0.5;
        size *= 0.4926;
    }
    grad /= e * freq;
    s.n = normalize(s.n - (t * grad.x + b * grad.y) * (slope * keep));
}

float MarbleVeins(float3 p, float fw)
{
    // Up to six warp octaves: close up, the vein edges keep breaking into
    // finer fractal detail instead of turning into smooth magnified curves.
    float warp = Fbm(p * 1.3, 6, fw * 1.3);
    float v = abs(sin((p.x * 1.7 + p.y * 0.6 + p.z * 1.1) + warp * 7.0));
    float veins = pow(saturate(1.0 - v), 6.0);
    // The veins are about 0.15 units wide: past that, their average coverage.
    veins = lerp(0.12, veins, Detail(0.15, fw));
    // Hairline veins about 0.03 units wide appear only up close.
    float fine = Detail(0.03, fw);
    if (fine > 0.0)
    {
        float warp2 = Fbm(p * 4.1 + 7.3, 3, fw * 4.1);
        float v2 = abs(sin(p.x * 5.3 - p.z * 3.1 + p.y * 2.0 + warp2 * 9.0));
        veins = max(veins, pow(saturate(1.0 - v2), 18.0) * 0.55 * fine);
    }
    return veins;
}

// Fine grain of polished stone (crystals, pores): a few percent of albedo
// variation at millimetre to centimetre scale, only where the footprint can
// resolve it.
float StoneGrain(float3 q, float fw)
{
    float keep = Detail(1.0 / 60.0, fw);
    if (keep <= 0.0)
        return 1.0;
    float g = Fbm(q * 60.0, 3, fw * 60.0);
    return lerp(1.0, 0.92 + 0.16 * g, keep);
}

// Coverage of grid lines `width` wide every `period` along one axis, filtered
// over a footprint `fw`: the exact box-filtered integral of the line pulse
// (a sawtooth's difference), so lines thinner than a pixel stay one steady
// line and far away settle to their average coverage instead of aliasing.
float GridLines1(float x, float period, float width, float fw)
{
    float w = max(fw, 1.0e-5);
    float duty = width / period;
    // Integral of the line indicator from 0 to x, in periods.
    float a = (x - 0.5 * w) / period + 0.5 * duty;
    float b = (x + 0.5 * w) / period + 0.5 * duty;
    float ia = floor(a) * duty + min(frac(a), duty);
    float ib = floor(b) * duty + min(frac(b), duty);
    return saturate((ib - ia) * period / w);
}

// The level-design grid: world-aligned on the two axes each face spans, a
// thin line every `scale` metres and a stronger one every fourth, over a
// faintly mottled base (so large flat areas still read as a surface).
void GridPattern(inout Surf s, Object o, float scale, bool detail, float fw)
{
    float3 an = abs(s.ng);
    float2 q = an.y > an.x && an.y > an.z ? s.p.xz : (an.x > an.z ? s.p.zy : s.p.xy);
    float minor = max(GridLines1(q.x, scale, 0.02 * scale, fw), GridLines1(q.y, scale, 0.02 * scale, fw));
    float major = max(GridLines1(q.x, scale * 4.0, 0.045 * scale, fw), GridLines1(q.y, scale * 4.0, 0.045 * scale, fw));
    float3 base = o.baseRough.rgb;
    if (detail)
    {
        float mottle = Fbm(s.p * (0.35 / scale), 3, fw * 0.35 / scale);
        base *= 0.94 + 0.12 * mottle;
    }
    float3 lineColor = o.pattern.rgb;
    float3 albedo = lerp(base, lerp(base, lineColor, 0.55), minor);
    s.albedo = lerp(albedo, lineColor, major);
    s.rough = saturate(o.baseRough.w * (1.0 + 0.15 * max(minor, major)));
}

void ApplyPattern(inout Surf s, Object o, bool detail, float fw)
{
    uint pattern = (uint)o.mat.z;
    float scale = o.mat.w;
    float3 p = s.p;
    if (pattern == PATTERN_GRID)
    {
        GridPattern(s, o, max(scale, 0.01), detail, fw);
        return;
    }
    // Surfaces seen only through a diffuse bounce get a cheap version of the
    // pattern: the bounce blurs the detail away anyway.
    if (!detail && pattern != PATTERN_WATER && pattern != PATTERN_TILES)
    {
        s.albedo *= pattern == PATTERN_WOOD ? 0.8 : 0.95;
        return;
    }
    if (pattern == PATTERN_TILES)
    {
        float2 q = p.xz / scale;
        float fwq = fw / scale;
        float2 cell = floor(q);
        float h = Hash21(cell + 17.0);
        float h2 = Hash21(cell * 3.1 + 5.0);
        float3 average = lerp(o.baseRough.rgb, o.pattern.rgb, 0.5) * 0.92;
        // Once a whole tile is smaller than a pixel only its average remains.
        float tileDetail = Detail(1.0, fwq);
        if (!detail || tileDetail <= 0.0)
        {
            float3 cheap = lerp(o.baseRough.rgb, o.pattern.rgb, h * 0.6 + 0.2) * 0.9;
            s.albedo = lerp(average, cheap, tileDetail);
            s.rough = o.baseRough.w * lerp(1.2, lerp(0.75, 1.35, h2), tileDetail);
            return;
        }
        float2 f = q - cell;
        float2 edge = min(f, 1.0 - f) * scale;
        float edgeDist = min(edge.x, edge.y);
        float veins = MarbleVeins(float3(q.x * 0.9 + h * 13.0, h2 * 7.0, q.y * 0.9), fwq * 0.9);
        float cloud = Fbm(float3(q * 2.5, h * 10.0), 5, fwq * 2.5);
        float3 tile = lerp(o.baseRough.rgb, o.pattern.rgb, h * 0.6 + cloud * 0.4);
        tile = lerp(tile, tile * 0.45, veins * 0.6);
        tile *= StoneGrain(float3(q, h * 10.0), fwq);
        float puddle = smoothstep(0.42, 0.62, Fbm(float3(p.xz * 0.23, 3.0), 3, fw * 0.23));
        float rough = o.baseRough.w * lerp(0.75, 1.35, h2) * lerp(1.0, 0.25, puddle);
        // Grout: an analytically widened step, so the joints stay one clean
        // line instead of breaking into dashes; far away they fade into the
        // average share of grout per tile.
        float halfFw = 0.5 * fw;
        float grout = 1.0 - smoothstep(0.004 - halfFw, 0.009 + halfFw, edgeDist);
        grout = lerp(0.026 / scale, grout, Detail(0.02, fw));
        float3 albedo = lerp(tile, float3(0.11, 0.105, 0.1), grout);
        s.albedo = lerp(average, albedo, tileDetail);
        s.rough = lerp(o.baseRough.w * 1.2, lerp(rough, 0.85, grout), tileDetail);
        // Bevel: tilt the normal into the grout so the joints catch reflections.
        float bevel = (1.0 - smoothstep(0.0, 0.02, edgeDist)) * Detail(0.03, fw);
        if (bevel > 0.0 && s.n.y > 0.5)
        {
            float2 dir = float2(f.x < 0.5 ? -1.0 : 1.0, f.y < 0.5 ? -1.0 : 1.0);
            float2 tilt = edge.x < edge.y ? float2(dir.x, 0.0) : float2(0.0, dir.y);
            s.n = normalize(float3(tilt.x * bevel * 0.35, 1.0, tilt.y * bevel * 0.35));
        }
        // Up close: the faint unevenness of a polished floor, which breaks up
        // reflections the way real stone does, and polish wear in the
        // roughness (millimetre scale).
        if (s.n.y > 0.5)
        {
            MicroBump(s, p, 9.0, 3, fw, 0.035);
            float wearKeep = Detail(1.0 / 150.0, fw);
            if (wearKeep > 0.0)
            {
                float wear = Fbm(float3(p.xz * 150.0, 2.0), 3, fw * 150.0);
                s.rough *= lerp(1.0, 0.8 + 0.45 * wear, wearKeep);
            }
        }
    }
    else if (pattern == PATTERN_PLASTER)
    {
        // Six octaves: the coarse trowel marks far away, fine grain up close.
        float n = Fbm(p * scale, 6, fw * scale);
        float stain = Fbm(p * scale * 0.15 + 4.0, 3, fw * scale * 0.15);
        s.albedo *= 0.82 + 0.28 * n;
        s.albedo = lerp(s.albedo, s.albedo * float3(0.86, 0.8, 0.72), smoothstep(0.45, 0.7, stain) * 0.5);
        // Sand speckle, a few millimetres across.
        float speckKeep = Detail(1.0 / 220.0, fw);
        if (speckKeep > 0.0)
        {
            float speck = Noise3(p * 220.0);
            s.albedo *= lerp(1.0, 0.9 + 0.2 * speck, speckKeep);
        }
        s.rough = saturate(s.rough * (0.9 + 0.2 * n));
        // Trowelled relief: centimetre bumps with sandy grain on top.
        MicroBump(s, p, 6.0, 4, fw, 0.22);
    }
    else if (pattern == PATTERN_MARBLE)
    {
        float veins = MarbleVeins(p * scale, fw * scale);
        float cloud = Fbm(p * scale * 3.0, 6, fw * scale * 3.0);
        s.albedo = lerp(s.albedo * (0.93 + 0.07 * cloud), o.pattern.rgb, veins * 0.8);
        s.albedo *= StoneGrain(p * scale, fw * scale);
        s.rough = s.rough * (0.8 + 0.4 * cloud);
        MicroBump(s, p, 12.0, 3, fw, 0.03);
    }
    else if (pattern == PATTERN_WATER)
    {
        float t = CamPosTime.w;
        float2 q = p.xz * scale;
        float2 grad = float2(0.0, 0.0);
        const float2 dirs[4] = { float2(1.0, 0.3), float2(-0.4, 1.0), float2(0.7, -0.8), float2(-1.0, -0.2) };
        const float freqs[4] = { 2.1, 3.3, 5.7, 8.9 };
        const float amps[4] = { 0.040, 0.026, 0.014, 0.008 };
        [unroll] for (int i = 0; i < 4; ++i)
        {
            float2 dn = normalize(dirs[i]);
            float phase = dot(dn, q) * freqs[i] + t * (1.2 + 0.35 * i);
            // A ripple shorter than the footprint would only add sparkle noise.
            float keep = detail ? Detail(TWO_PI / (freqs[i] * scale), fw * 2.0) : 1.0;
            grad += dn * (amps[i] * freqs[i] * cos(phase) * keep);
        }
        s.n = normalize(float3(-grad.x, 1.0, -grad.y));
    }
    else if (pattern == PATTERN_WOOD)
    {
        float3 q = p * scale;
        float fwq = fw * scale;
        // Every face uses its own two visible axes: fibres run horizontally
        // (along x, or along z on faces that look along x), planks stack
        // across them (vertically on side faces, along z on top faces), and
        // `w` is depth into the face. So each face shows long grain and slats.
        float3 an = abs(s.ng);
        bool top = an.y > 0.7;
        bool alongZ = !top && an.x > an.z;
        float u = alongZ ? q.z : q.x;          // along the fibres
        float v = top ? q.z : q.y;             // across the planks
        float w = top ? q.y : (alongZ ? q.x : q.z);
        float plank = floor(v * 2.0);
        float h = Hash21(float2(plank, alongZ ? 7.0 : 3.0));
        float grain = Fbm(float3(u * 0.6, w * 8.0, (v + h * 10.0) * 8.0), 7, fwq * 8.0);
        // Growth rings: a sawtooth (light earlywood darkening gradually into
        // a thin latewood line), gently wavy with the grain.
        float rings = frac((v * 6.0 + grain * 1.1 + h * 5.0));
        float ringMix = lerp(0.3, rings * rings * rings, Detail(1.0 / 6.0, fwq));
        float3 wood = lerp(o.baseRough.rgb, o.pattern.rgb, ringMix * 0.7 + h * 0.3);
        // Up close: individual fibres (fine streaks long along the grain) and
        // small pores, a few percent darker.
        float fibreKeep = Detail(1.0 / 150.0, fwq);
        if (fibreKeep > 0.0)
        {
            float fibre = Fbm(float3(u * 3.0, w * 150.0, v * 150.0 + h * 31.0), 3, fwq * 150.0);
            float pore = smoothstep(0.72, 0.86, Noise3(float3(u * 45.0, w * 420.0, v * 420.0)));
            wood *= lerp(1.0, (0.88 + 0.24 * fibre) * (1.0 - 0.18 * pore), fibreKeep);
        }
        float seamDist = min(frac(v * 2.0), 1.0 - frac(v * 2.0));
        float seam = 1.0 - smoothstep(0.0, 0.02 + fwq * 2.0, seamDist);
        seam = lerp(0.04, seam, Detail(0.02, fwq * 2.0));
        s.albedo = lerp(wood, wood * 0.35, seam);
        s.rough = o.baseRough.w * (0.85 + 0.3 * grain);
        // Grain relief, stretched along the fibres.
        float3 pr = alongZ ? float3(p.x, p.y, p.z * 0.12) : float3(p.x * 0.12, p.y, p.z);
        MicroBump(s, pr, 40.0, 3, fw, 0.1);
    }
    else if (pattern == PATTERN_BRUSHED)
    {
        float keep = Detail(1.0 / 90.0, fw);
        float streak = keep > 0.0 ? Noise3(float3(p.x * 2.0, p.y * 90.0, p.z * 2.0)) : 0.5;
        streak = lerp(0.5, streak, keep);
        s.rough = saturate(o.baseRough.w * (0.85 + 0.3 * streak));
        s.albedo *= 0.93 + 0.07 * streak;
    }
}

// The tiled plaza ends in dusty ground, so the horizon is terrain instead of
// an endless floor.
void GroundEdge(inout Surf s, float fw)
{
    float edge = max(abs(s.p.x), abs(s.p.z + 1.5));
    // The noise shifts the border by at most +-1 (Noise3 is in [0, 1)), so
    // inside 12.5 the smoothstep below is 0 whatever the noise: skip it.
    if (edge <= 12.5)
        return;
    float outside = smoothstep(13.5, 15.5, edge + (Noise3(s.p * 0.35) - 0.5) * 2.0);
    if (outside > 0.0)
    {
        float fine = Detail(0.37, fw);
        float n = Noise3(s.p * 0.6) * 0.6 + lerp(0.5, fine > 0.0 ? Noise3(s.p * 2.7) : 0.5, fine) * 0.4;
        float3 dirt = lerp(float3(0.36, 0.3, 0.22), float3(0.5, 0.43, 0.33), n);
        s.albedo = lerp(s.albedo, dirt, outside);
        s.rough = lerp(s.rough, 0.95, outside);
        s.n = normalize(lerp(s.n, s.ng, outside));
    }
}

// Fills the material part of `s` (position, normals and object already set).
// `fw` is the pixel footprint width in metres (0: unfiltered).
void ShadeSurface(inout Surf s, Object o, float3 rd, bool detail, float fw)
{
    s.albedo = o.baseRough.rgb;
    s.rough = o.baseRough.w;
    s.metal = o.emitMetal.w;
    s.emit = o.emitMetal.rgb;
    s.trans = o.mat.x;
    s.ior = max(o.mat.y, 1.0);
    s.specScale = o.pattern.w > 0.0 ? o.pattern.w : 1.0;
    if ((uint)o.mat.z != PATTERN_NONE && s.front)
    {
        ApplyPattern(s, o, detail, fw);
        if ((uint)o.mat.z == PATTERN_TILES)
            GroundEdge(s, fw);
    }
    // Keep the shading normal on the visible side of the geometric normal.
    if (dot(s.n, -rd) < 0.02)
        s.n = normalize(s.n + s.ng * (0.02 - dot(s.n, -rd)));
    s.rough = clamp(s.rough, 0.02, 1.0);
}

Surf BuildSurface(Hit hit, float3 ro, float3 rd, bool detail, float fw)
{
    Object o = Objects[hit.obj];
    Surf s;
    s.p = ro + rd * hit.t;
    float3 n = NormalToWorld(o, hit.nLocal);
    s.front = dot(n, rd) < 0.0;
    s.ng = s.front ? n : -n;
    s.n = s.ng;
    s.obj = hit.obj;
    s.albedo = float3(0.0, 0.0, 0.0);
    s.rough = 1.0;
    s.metal = 0.0;
    s.emit = float3(0.0, 0.0, 0.0);
    s.trans = 0.0;
    s.ior = 1.5;
    s.specScale = 1.0;
    ShadeSurface(s, o, rd, detail, fw);
    // Bump and relief can tilt the shading normal away from the viewer near
    // silhouettes; its BSDF is then zero and the pixel turns black (a dark
    // stair-stepped rim on every curved object). Bend it back just enough to
    // face the eye, the usual fix in production renderers.
    float facing = dot(s.n, -rd);
    if (facing < 0.05)
        s.n = normalize(s.n + (-rd) * (0.05 - facing));
    return s;
}

// --------------------------------------------------------------------------
// Microfacet BSDF: Lambert diffuse + GGX specular, VNDF importance sampling.
// --------------------------------------------------------------------------

float DGgx(float NoH, float a2)
{
    float d = (NoH * a2 - NoH) * NoH + 1.0;
    return a2 / (PI * d * d);
}

float G1Smith(float NoX, float a2)
{
    return 2.0 * NoX / (NoX + sqrt(a2 + (1.0 - a2) * NoX * NoX));
}

float3 FSchlick(float3 f0, float c)
{
    float k = pow(1.0 - saturate(c), 5.0);
    return f0 + (1.0 - f0) * k;
}

float3 DiffuseAlbedo(Surf s)
{
    return s.albedo * (1.0 - s.metal) * (1.0 - s.trans);
}

// The parts of the BSDF that depend only on the surface and the view
// direction, worked out once per vertex.
struct BsdfCtx
{
    float3 f0;
    float3 diffuse;    // diffuse albedo
    float NoV;
    float alpha;
    float a2;
    float g1v;         // Smith masking towards the viewer
    float pSpec;       // probability of sampling the specular lobe
};

BsdfCtx MakeBsdfCtx(Surf s, float3 v)
{
    BsdfCtx c;
    c.f0 = SpecularF0(s.albedo, s.metal, s.ior, s.specScale);
    c.diffuse = DiffuseAlbedo(s);
    c.NoV = dot(s.n, v);
    c.alpha = max(s.rough * s.rough, 0.0015);
    c.a2 = c.alpha * c.alpha;
    c.g1v = G1Smith(c.NoV, c.a2);
    float spec = Luma(FSchlick(c.f0, c.NoV));
    float diff = Luma(c.diffuse) * (1.0 - spec);
    c.pSpec = s.metal > 0.99 ? 1.0 : clamp(spec / max(spec + diff, 1.0e-4), 0.1, 0.9);
    return c;
}

// Evaluates f * cos for both lobes and the pdf of sampling `l`.
void EvalBsdf(Surf s, BsdfCtx c, float3 v, float3 l, out float3 fd, out float3 fs, out float pdf)
{
    fd = float3(0.0, 0.0, 0.0);
    fs = float3(0.0, 0.0, 0.0);
    pdf = 0.0;
    float NoL = dot(s.n, l);
    if (NoL <= 0.0 || c.NoV <= 0.0 || dot(s.ng, l) <= 0.0)
        return;
    float3 h = normalize(v + l);
    float NoH = saturate(dot(s.n, h));
    float VoH = saturate(dot(v, h));
    float3 F = FSchlick(c.f0, VoH);
    float D = DGgx(NoH, c.a2);
    float G = c.g1v * G1Smith(NoL, c.a2);
    float inv4NoV = 0.25 / c.NoV;
    fs = F * (D * G * inv4NoV);
    fd = c.diffuse * (1.0 - F) * (INV_PI * NoL);
    float pdfSpec = c.g1v * D * inv4NoV;
    float pdfDiff = NoL * INV_PI;
    pdf = c.pSpec * pdfSpec + (1.0 - c.pSpec) * pdfDiff;
}

float FresnelDielectric(float cosI, float eta)
{
    float sinT2 = eta * eta * (1.0 - cosI * cosI);
    if (sinT2 >= 1.0)
        return 1.0;
    float cosT = sqrt(1.0 - sinT2);
    float rs = (eta * cosI - cosT) / (eta * cosI + cosT);
    float rp = (cosI - eta * cosT) / (cosI + eta * cosT);
    return 0.5 * (rs * rs + rp * rp);
}

// --------------------------------------------------------------------------
// Direct light
// --------------------------------------------------------------------------

float3 OffsetRay(Surf s, float3 dir)
{
    return s.p + s.ng * (dot(dir, s.ng) >= 0.0 ? RAY_EPS : -RAY_EPS) * 2.0;
}

// Below this solid-angle-weighted luminance an emitter is too faint here to be
// worth a shadow ray.
#define EMITTER_SHADOW_THRESHOLD 0.002

// The emitters' (sphere lights') direct light on `s`, deterministic: the BSDF
// towards each light's centre times its radiance and solid angle, occluded by
// one shadow ray to the centre when `shadowed`.
void EmittersDirect(Surf s, BsdfCtx c, float3 v, bool shadowed, out float3 outD, out float3 outS)
{
    outD = float3(0.0, 0.0, 0.0);
    outS = float3(0.0, 0.0, 0.0);
    uint lightCount = Counts.y;
    [loop] for (uint i = 0; i < lightCount; ++i)
    {
        Light light = Lights[i];
        float3 toLight = light.posRadius.xyz - s.p;
        float d2 = dot(toLight, toLight);
        float r2 = light.posRadius.w * light.posRadius.w;
        if (d2 <= r2 * 1.01)
            continue;
        float d = sqrt(d2);
        float3 l = toLight / d;
        float3 fd;
        float3 fs;
        float pdf;
        EvalBsdf(s, c, v, l, fd, fs, pdf);
        if (MaxOf(fd + fs) <= 0.0)
            continue;
        float3 e = light.emission.rgb * (PI * r2 / d2);
        if (shadowed && Luma(e) > EMITTER_SHADOW_THRESHOLD)
            e *= ShadowVisibility(OffsetRay(s, l), l, d - light.posRadius.w);
        outD += fd * e;
        outS += fs * e;
    }
}

// --------------------------------------------------------------------------
// Deterministic shading of secondary hits: surfaces seen in a mirror, through
// glass, or along a glossy reflection. The sun with an exact shadow ray to its
// centre, the emitters analytically, and everything else (sky light, bounced
// light) from the irradiance probes. No random numbers anywhere.
// --------------------------------------------------------------------------

#define MIRROR_ROUGHNESS 0.137

// The radiance a secondary hit `s` sends back along -v. `sunSpecular` scales
// the hit's own sun glint (seen through a rough lobe it is blurred away).
float3 ShadeHit(Surf s, float3 v, float sunSpecular)
{
    if (MaxOf(s.emit) > 0.0)
        return s.emit;
    if (s.trans > 0.5)
    {
        // Glass seen in a reflection: what lies behind it, tinted.
        return SkyRadiance(-v) * sqrt(s.albedo) * 0.9;
    }
    BsdfCtx c = MakeBsdfCtx(s, v);
    float3 color = float3(0.0, 0.0, 0.0);
    float3 fd;
    float3 fs;
    float pdf;
    EvalBsdf(s, c, v, SunDir.xyz, fd, fs, pdf);
    if (MaxOf(fd + fs) > 0.0)
        color += (fd + fs * sunSpecular) * SunIrradiance() *
                 ShadowVisibility(OffsetRay(s, SunDir.xyz), SunDir.xyz, FAR_T);
    float3 ed;
    float3 es;
    EmittersDirect(s, c, v, false, ed, es);
    color += ed + es * sunSpecular;
    float NoV = saturate(c.NoV);
    color += c.diffuse * ProbeLight(s.p, s.n, v);
    color += EnvBrdfApprox(c.f0, NoV, s.rough) * ProbeLight(s.p, reflect(-v, s.n), v);
    return color;
}

// The radiance a mirror at `s` reflects towards the eye (direction -rd).
// `travelled` is the eye-to-mirror distance, for the reflected texture's
// level of detail. `hitObject` receives the object seen in the mirror
// (NO_OBJECT for the sky), which the edge anti-aliasing compares.
float3 MirrorReflection(Surf s, float3 rd, float travelled, out uint hitObject)
{
    hitObject = NO_OBJECT;
    float3 r = reflect(rd, s.n);
    if (dot(r, s.ng) <= 0.0)
        r = reflect(r, s.ng);
    float3 ro = OffsetRay(s, r);
    Hit hit = TraceClosest(ro, r);
    if (hit.obj == 0xFFFFFFFFu)
        return PrimarySky(r);
    hitObject = hit.obj & 0xFFu;
    // Ray cone after the mirror: its width there is the pixel footprint, and
    // a curved mirror adds 2 * width / radius of spread (a small chrome ball
    // fans one pixel over a wide patch of the room). The reflected surface's
    // procedural detail is filtered to that footprint: cheaper to evaluate,
    // and the reflection does not shimmer.
    Object mirror = Objects[s.obj];
    uint shape = (uint)mirror.shape.x;
    float width = travelled * Footprint.x;
    float radius = shape == SHAPE_SPHERE ? mirror.bound.w : mirror.bound.w * 0.7;
    float curvature = shape == SHAPE_SPHERE || shape == SHAPE_CYLINDER ? 2.0 / max(radius, 0.01) : 0.0;
    float spread = Footprint.x + width * curvature;
    Surf h = BuildSurface(hit, ro, r, true, (width + hit.t * spread) * Footprint.y);
    return ApplyFog(ShadeHit(h, -r, 1.0), ro, r, hit.t);
}

// Glass seen directly, at render resolution and without randomness: the
// reflection and the refraction are both traced and blended by the exact
// Fresnel term. The refracted ray crosses the object (in through this
// surface, out through the far side), is tinted once per crossing, and shades
// whatever lies behind it like a mirror hit.
float3 GlassRadiance(Surf s, float3 rd, float travelled, out uint hitObject)
{
    float eta = s.front ? 1.0 / s.ior : s.ior;
    float cosI = saturate(dot(-rd, s.ng));
    float F = FresnelDielectric(cosI, eta);
    float3 tint = sqrt(s.albedo);

    uint reflectedObject;
    float3 reflected = MirrorReflection(s, rd, travelled, reflectedObject);
    hitObject = reflectedObject;

    float3 refracted = float3(0.0, 0.0, 0.0);
    float3 t1 = refract(rd, s.ng, eta);
    if (dot(t1, t1) > 1.0e-6)
    {
        t1 = normalize(t1);
        float3 ro = s.p - s.ng * (RAY_EPS * 2.0);
        float3 dir = t1;
        float3 throughput = tint;
        // Inside the glass: find where the ray leaves this object.
        float3 lo;
        float3 ld;
        LocalRay(s.obj, ro, dir, lo, ld);
        float t;
        float3 nl;
        if (s.front && IntersectLocal((uint)Objects[s.obj].shape.x, lo, ld, FAR_T, t, nl))
        {
            float3 exitP = ro + dir * t;
            float3 nOut = NormalToWorld(Objects[s.obj], nl);  // points out of the object
            float3 t2 = refract(dir, -nOut, s.ior);
            if (dot(t2, t2) > 1.0e-6)
            {
                dir = normalize(t2);
                throughput *= tint;
            }
            else
            {
                dir = reflect(dir, -nOut);  // total internal reflection: one bounce, then out
            }
            ro = exitP + dir * (RAY_EPS * 4.0);
        }
        Hit hit = TraceClosest(ro, dir);
        float3 behind;
        if (hit.obj == 0xFFFFFFFFu)
        {
            behind = PrimarySky(dir);
        }
        else
        {
            // What is seen through the glass is the more prominent edge.
            if (F < 0.5)
                hitObject = hit.obj & 0xFFu;
            Surf h = BuildSurface(hit, ro, dir, true, (travelled + hit.t) * Footprint.x * Footprint.y);
            behind = ApplyFog(ShadeHit(h, -dir, 1.0), ro, dir, hit.t);
        }
        refracted = behind * throughput;
    }
    return reflected * F + refracted * (1.0 - F);
}

// Rebuilds a G-buffer surface: position from the depth, geometric normal
// analytically from the shape, material from the G-buffer and the object.
Surf SurfaceFromG(GSample g, float3 p, float3 rd)
{
    Object o = Objects[g.obj];
    Surf s;
    float3 n = NormalToWorld(o, LocalNormalAt((uint)o.shape.x, ToLocalPoint(o, p)));
    s.front = dot(n, rd) < 0.0;
    s.ng = s.front ? n : -n;
    s.n = g.normal;
    // The G-buffer depth keeps 15 mantissa bits: lift the point off the
    // surface by more than that error so its rays do not self-intersect.
    s.p = p + s.ng * (g.depth * 6.0e-5);
    s.obj = g.obj;
    s.albedo = g.albedo;
    s.rough = max(g.rough, 0.02);
    s.metal = o.emitMetal.w;
    s.emit = o.emitMetal.rgb;
    s.trans = o.mat.x;
    s.ior = max(o.mat.y, 1.0);
    s.specScale = o.pattern.w > 0.0 ? o.pattern.w : 1.0;
    return s;
}

// True for surfaces whose reflection is traced per render pixel (reflect.hlsl)
// rather than taken from the filtered glossy reflections: glass, and objects
// whose base material is smooth.
bool TracedReflection(Object o)
{
    return MaxOf(o.emitMetal.rgb) <= 0.0 && (o.mat.x > 0.5 || o.baseRough.w < MIRROR_ROUGHNESS);
}
