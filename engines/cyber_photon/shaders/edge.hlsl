// Photon -- edge anti-aliasing inside the frame (render resolution).
//
// The visibility pass traces one ray through each pixel's centre, so a pixel
// on a silhouette, a crease or an edge seen in a mirror takes the colour of
// whichever surface its centre hit: stair steps. Instead of hiding them with
// colour from earlier frames (temporal anti-aliasing, which blurs and smears
// when the camera moves), every edge pixel is resolved again within the same
// frame from 4, 8 or 16 sub-pixel geometry rays at the standard multisample
// positions, so its colour is the true area coverage of the surfaces in it:
//
//   - each sub-sample ray finds the surface under it (object and geometric
//     normal);
//   - its colour is reconstructed from the already shaded pixels around the
//     edge that lie on the same surface (same object, a normal that agrees),
//     weighted by their distance from the sub-sample (as subpixel
//     reconstruction anti-aliasing does: geometry at a high rate, shading at
//     the pixel rate);
//   - a sub-sample that hits the sky is shaded exactly, and one that hits a
//     surface no neighbour shows (a feature thinner than a pixel) is shaded
//     on its own;
//   - a sub-sample on glass or a mirror traces its own reflection (and
//     refraction), so edges seen in reflections are resolved like
//     silhouettes instead of blended from the neighbours' centres;
//   - the sub-samples are averaged with weights 1 / (1 + luminance) (Karis), so
//     a very bright surface cannot leave a jagged rim after tone mapping.
//
// The work is only where it is needed: shade.hlsl appends the edge pixels to
// a list and the passes here run once per listed pixel (indirect dispatch).
//
// Variants:
//   EDGE_ARGS     one thread: turns the count into dispatch arguments and
//                 clears the counter (push constant 1: clear only)
//   EDGE_AA       one thread per edge pixel: the anti-aliased colour
//   EDGE_RESOLVE  one thread per edge pixel: writes it into the HDR image

#include "scene.hlsl"

RWStructuredBuffer<uint> EdgeCounter : register(u1, space0);  // [0] running count, [1] this frame's count

#ifdef EDGE_ARGS

RWStructuredBuffer<uint> EdgeArgs : register(u2, space0);     // dispatch x, y, z

cbuffer PassParams : register(b0, space0)
{
    uint ClearOnly;
    uint PassPad0;
    uint PassPad1;
    uint PassPad2;
};

[numthreads(1, 1, 1)]
void main()
{
    if (ClearOnly != 0u)
    {
        EdgeCounter[0] = 0u;
        EdgeCounter[1] = 0u;
        return;
    }
    uint count = min(EdgeCounter[0], Bvh.w);
    EdgeArgs[0] = max((count + 63u) / 64u, 1u);
    EdgeArgs[1] = 1u;
    EdgeArgs[2] = 1u;
    EdgeCounter[1] = count;
    EdgeCounter[0] = 0u;
}

#elif defined(EDGE_RESOLVE)

StructuredBuffer<float4> EdgeIn : register(t9, space0);
RWTexture2D<float4> HdrOut : register(u4, space0);

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= EdgeCounter[1])
        return;
    float4 v = EdgeIn[id.x];
    uint packed = asuint(v.w);
    HdrOut[uint2(packed & 0xFFFFu, (packed >> 16) & 0x7FFFu)] = float4(v.rgb, 1.0);
}

#else  // EDGE_AA

StructuredBuffer<uint3> GNative : register(t4, space0);
StructuredBuffer<uint> EdgeList : register(t5, space0);
Texture2D<float4> HdrIn : register(t8, space0);
StructuredBuffer<float4> Exposure : register(t10, space0);
StructuredBuffer<uint3> Refl : register(t6, space0);  // reflect.hlsl's per-pixel traced reflections
RWStructuredBuffer<float4> EdgeOut : register(u3, space0);

// Sub-pixel positions in 1/16 pixel: the standard Direct3D multisample
// patterns for 4, 8 and 16 samples.
static const int2 kPattern4[4] = { int2(-2, -6), int2(6, -2), int2(-6, 2), int2(2, 6) };
static const int2 kPattern8[8] = { int2(1, -3), int2(-1, 3), int2(5, 1), int2(-3, -5),
                                   int2(-5, 5), int2(-7, -1), int2(3, 7), int2(7, -7) };
static const int2 kPattern16[16] = { int2(1, 1), int2(-1, -3), int2(-3, 2), int2(4, -1),
                                     int2(-5, -2), int2(2, 5), int2(5, 3), int2(3, -5),
                                     int2(-2, 6), int2(0, -7), int2(-4, -6), int2(-6, 4),
                                     int2(-8, 0), int2(7, -4), int2(6, 7), int2(-7, -8) };

// The 3 x 3 neighbourhood, row by row.
static const int2 kNeighbour[9] = { int2(-1, -1), int2(0, -1), int2(1, -1), int2(-1, 0), int2(0, 0),
                                    int2(1, 0), int2(-1, 1), int2(0, 1), int2(1, 1) };

// Two samples (the Direct3D 2x pattern): with the pixel's own centre they
// make three, enough for an edge seen in a smooth mirror or glass.
static const int2 kPattern2[2] = { int2(4, 4), int2(-4, -4) };

float2 SubSample(uint k, uint count)
{
    int2 s = count >= 16u ? kPattern16[k] : (count >= 8u ? kPattern8[k] : (count >= 4u ? kPattern4[k] : kPattern2[k]));
    return float2(s) * (1.0 / 16.0);
}

// The surface a sub-sample ray hit, with its procedural detail filtered to
// the pixel footprint (as the visibility pass does).
Surf SubSampleSurface(Hit hit, float3 ro, float3 rd)
{
    Object o = Objects[hit.obj];
    float cosView = max(abs(dot(NormalToWorld(o, hit.nLocal), rd)), 0.04);
    return BuildSurface(hit, ro, rd, true, hit.t * Footprint.x * rsqrt(cosView) * Footprint.y);
}

// A surface no neighbouring pixel shows: shaded on its own (the sun with a
// hard shadow ray, the emitters, the probes).
float3 ShadeOrphan(Hit hit, float3 ro, float3 rd)
{
    return ApplyFog(ShadeHit(SubSampleSurface(hit, ro, rd), -rd, 1.0), ro, rd, hit.t);
}

// How much of a colour change at distance `dist` survives the fog (fog is
// linear in the colour behind it).
float FogFactor(float3 ro, float3 rd, float dist)
{
    return (Counts.w & FLAG_FOG) != 0u ? FogTransmittance(ro, rd, min(dist, 2000.0)) : 1.0;
}

// The reflection reflect.hlsl traced this frame for render pixel `q` on
// object `obj` (8 bits), if any.
bool NeighbourReflection(int2 q, uint rw, uint obj, out float3 radiance)
{
    uint3 r = Refl[(uint)q.y * rw + (uint)q.x];
    radiance = float3(UnpackHalf2(r.x), UnpackHalf2(r.y).x);
    return (r.z & 0x100u) != 0u && (r.z & 0xFFu) == obj && (r.z >> 17) == (Counts.z & 0x7FFFu) &&
           IsFinite3(radiance);
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= EdgeCounter[1])
        return;
    uint packed = EdgeList[id.x];
    int2 centre = int2(packed & 0xFFFFu, (packed >> 16) & 0x7FFFu);
    bool reflectionOnly = (packed & kEdgeReflectionOnly) != 0u;
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    float3 eye = CamPosTime.xyz;

    // The shaded 3 x 3 neighbourhood: object, normal, colour, and the
    // reflection traced for it (mirrors and glass).
    uint nObj[9];
    float3 nNormal[9];
    float3 nColor[9];
    float3 nRefl[9];
    bool nHasRefl[9];
    [unroll] for (int i = 0; i < 9; ++i)
    {
        int2 q = clamp(centre + kNeighbour[i], int2(0, 0), int2(rw - 1u, rh - 1u));
        uint3 g = GNative[(uint)q.y * rw + (uint)q.x];
        nObj[i] = GObject(g.x);
        nNormal[i] = UnpackNormal(g.y);
        nColor[i] = HdrIn.Load(int3(q, 0)).rgb;
        nHasRefl[i] = NeighbourReflection(q, rw, nObj[i], nRefl[i]);
    }

    float exposure = max(Exposure[0].x * exp2(Post.x), 1.0e-6);
    // Silhouettes and creases take the tier's sample count. An edge seen only
    // in a smooth mirror or glass needs no more geometry: two traced
    // reflections plus the pixel's own (already shaded, at its centre)
    // resolve it at a fraction of the cost.
    uint count = reflectionOnly ? 2u : (Bvh.z >= 16u ? 16u : (Bvh.z >= 8u ? 8u : 4u));
    float3 sum = float3(0.0, 0.0, 0.0);
    float weightSum = 0.0;
    if (reflectionOnly)
    {
        float w = 1.0 / (1.0 + Luma(nColor[4]) * exposure);
        sum = nColor[4] * w;
        weightSum = w;
    }
    [loop] for (uint k = 0u; k < count; ++k)
    {
        float2 offset = SubSample(k, count);
        float3 rd = RenderRayDir(float2(centre) + 0.5 + offset);
        Hit hit = TraceClosest(eye, rd);
        float3 c;
        if (hit.obj == 0xFFFFFFFFu)
        {
            c = ApplyFog(PrimarySky(rd), eye, rd, 1.0e4);
        }
        else
        {
            Object o = Objects[hit.obj];
            float3 ng = NormalToWorld(o, hit.nLocal);
            if (dot(ng, rd) > 0.0)
                ng = -ng;
            float3 match = float3(0.0, 0.0, 0.0);
            float matchWeight = 0.0;
            float3 reflSum = float3(0.0, 0.0, 0.0);
            float reflWeight = 0.0;
            [unroll] for (int j = 0; j < 9; ++j)
            {
                if (nObj[j] != (hit.obj & 0xFFu))
                    continue;
                float agree = dot(nNormal[j], ng);
                if (agree < 0.7)
                    continue;  // another face of the same object
                float2 d = float2(kNeighbour[j]) - offset;
                float w = exp(-2.0 * dot(d, d)) * agree * agree;
                match += nColor[j] * w;
                matchWeight += w;
                if (nHasRefl[j])
                {
                    reflSum += nRefl[j] * w;
                    reflWeight += w;
                }
            }
            if (TracedReflection(o) && o.mat.x > 0.5)
            {
                // Glass: a pixel's colour is its traced reflection and
                // refraction (shade.hlsl), so every sub-sample traces its own.
                uint seen;
                c = ApplyFog(GlassRadiance(SubSampleSurface(hit, eye, rd), rd, hit.t, seen), eye, rd, hit.t);
            }
            else
            {
                c = matchWeight > 1.0e-4 ? match / matchWeight : ShadeOrphan(hit, eye, rd);
                if (TracedReflection(o))
                {
                    // A mirror: the neighbours' reflections are a blend of
                    // what each pixel's centre saw, which would leave the
                    // reflected edges as stair steps. The sub-sample traces
                    // its own reflection, which replaces that blend in the
                    // neighbours' colour (the rest of their shading - diffuse,
                    // sun, contact occlusion - stays reconstructed).
                    Surf s = SubSampleSurface(hit, eye, rd);
                    float mirror = 1.0 - smoothstep(0.08, 0.135, s.rough);
                    if (mirror > 0.0)
                    {
                        uint seen;
                        float3 own = MirrorReflection(s, rd, hit.t, seen);
                        float3 replaced = matchWeight > 1.0e-4
                                              ? (reflWeight > 1.0e-4 ? reflSum / reflWeight : own)
                                              : float3(0.0, 0.0, 0.0);
                        float NoV = saturate(dot(s.n, -rd));
                        float3 reflectance =
                            EnvBrdfApprox(SpecularF0(s.albedo, s.metal, s.ior, s.specScale), NoV, max(s.rough, 0.02));
                        c = max(c + reflectance * mirror * (own - replaced) * FogFactor(eye, rd, hit.t), 0.0);
                    }
                }
            }
        }
        float w = 1.0 / (1.0 + Luma(c) * exposure);
        sum += c * w;
        weightSum += w;
    }
    float3 result = sum / max(weightSum, 1.0e-6);
    if (!IsFinite3(result))
        result = nColor[4];
    EdgeOut[id.x] = float4(result, asfloat(packed));
}

#endif
