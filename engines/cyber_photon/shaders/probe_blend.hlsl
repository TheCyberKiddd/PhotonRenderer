// Photon -- folds the probe rays of this update into the probes' maps.
//
// One group per refreshed probe, one thread per texel of its octahedral map
// (with the one-texel border). Every interior texel averages the rays around
// its direction and blends the result with what the probe held before:
//
//   IRRADIANCE  cosine-weighted mean radiance of the rays (irradiance / pi);
//               back-face hits are left out
//   DISTANCE    mean and mean square of the hit distance (capped at the
//               longest ray), weighted by a sharp power of the cosine, for
//               the Chebyshev visibility test; also classifies the probe:
//               more than a quarter of its rays hitting back faces means it
//               sits inside geometry and is never read
//
// The blend weight of the old value (the history weight) gives the probes
// their memory; a large change of light lowers it so a switched light or a
// moved object shows within a few updates. A probe's first update (or a
// reset) starts from scratch. The border texels repeat the interior texels
// the octahedral map wraps to, so bilinear lookups are seamless.
//
// The probes' history lives in structured buffers (raw buffer reads and
// writes work on every GPU); the atlas textures the shading passes sample are
// written alongside.

#define PROBE_WRITE
#define PROBE_PASS
#include "common.hlsl"
#include "probes.hlsl"

StructuredBuffer<float4> RayIn : register(t0, space0);
RWStructuredBuffer<uint> ProbeStatesOut : register(u2, space0);

#ifdef DISTANCE
#define TEXELS 16u
#define INTERIOR 14u
RWTexture2D<float2> AtlasOut : register(u1, space0);
RWStructuredBuffer<float2> History : register(u3, space0);
#else
#define TEXELS 8u
#define INTERIOR 6u
RWTexture2D<float4> AtlasOut : register(u0, space0);
RWStructuredBuffer<float4> History : register(u3, space0);
#endif

#define MAX_RAYS 256u

groupshared float4 Rays[MAX_RAYS];
groupshared float3 Directions[MAX_RAYS];
groupshared float4 Texels[TEXELS * TEXELS];
groupshared uint Backfaces;

// The interior texel a border texel repeats (itself for interior texels).
uint2 BorderSource(uint2 t)
{
    const uint last = TEXELS - 1u;
    bool left = t.x == 0u;
    bool right = t.x == last;
    bool top = t.y == 0u;
    bool bottom = t.y == last;
    if ((left || right) && (top || bottom))
        return uint2(left ? last - 1u : 1u, top ? last - 1u : 1u);
    if (top || bottom)
        return uint2(last - t.x, top ? 1u : last - 1u);
    if (left || right)
        return uint2(left ? 1u : last - 1u, last - t.y);
    return t;
}

[numthreads(TEXELS, TEXELS, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 group : SV_GroupID, uint gi : SV_GroupIndex)
{
    uint slot = group.x;
    uint probe = (ProbeFirst + slot) % ProbeCounts.w;
    uint stride = ProbeLayout.x;
    uint rays = min(stride, MAX_RAYS);
    if (gi == 0u)
        Backfaces = 0u;
    float3x3 rotation = ProbeRotation(ProbeSeed);
    GroupMemoryBarrierWithGroupSync();
    for (uint r = gi; r < rays; r += TEXELS * TEXELS)
    {
        float4 ray = RayIn[slot * stride + r];
        Rays[r] = ray;
        Directions[r] = ProbeRayDirection(r, stride, rotation);
        if (ray.w < 0.0)
            InterlockedAdd(Backfaces, 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    float keepOld = asfloat(ProbeKeep);
    bool fresh = ProbeStatesOut[probe] == PROBE_STATE_NEW || !(keepOld > 0.0);
    bool interior = gtid.x >= 1u && gtid.y >= 1u && gtid.x <= INTERIOR && gtid.y <= INTERIOR;
    if (interior)
    {
        uint2 ip = gtid.xy - 1u;
        float2 oct = ((float2(ip) + 0.5) / (float)INTERIOR) * 2.0 - 1.0;
        float3 dir = OctDecode(oct);
        uint texel = probe * INTERIOR * INTERIOR + ip.y * INTERIOR + ip.x;
#ifdef DISTANCE
        float2 sum = float2(0.0, 0.0);
        float weightSum = 0.0;
        [loop] for (uint k = 0u; k < rays; ++k)
        {
            float w = pow(saturate(dot(dir, Directions[k])), 50.0);
            float d = min(abs(Rays[k].w), ProbeOrigin.w);
            sum += float2(d, d * d) * w;
            weightSum += w;
        }
        float2 value = weightSum > 1.0e-6 ? sum / weightSum : float2(ProbeOrigin.w, ProbeOrigin.w * ProbeOrigin.w);
        if (!fresh)
            value = lerp(value, History[texel], keepOld);
        History[texel] = value;
        Texels[gi] = float4(value, 0.0, 0.0);
#else
        float3 sum = float3(0.0, 0.0, 0.0);
        float weightSum = 0.0;
        [loop] for (uint k = 0u; k < rays; ++k)
        {
            float4 ray = Rays[k];
            if (ray.w < 0.0)
                continue;
            float w = saturate(dot(dir, Directions[k]));
            sum += ray.rgb * w;
            weightSum += w;
        }
        float3 value = weightSum > 1.0e-6 ? sum / weightSum : float3(0.0, 0.0, 0.0);
        if (!fresh)
        {
            float3 old = History[texel].rgb;
            float keep = keepOld;
            // A large change of light: let it through faster.
            float change = MaxOf(abs(value - old)) / max(MaxOf(old), 0.05);
            if (change > 0.75)
                keep *= 0.8;
            if (change > 2.0)
                keep *= 0.5;
            value = lerp(value, old, keep);
        }
        History[texel] = float4(value, 1.0);
        Texels[gi] = float4(value, 1.0);
#endif
    }
    GroupMemoryBarrierWithGroupSync();

    uint2 source = BorderSource(gtid.xy);
    float4 v = Texels[source.y * TEXELS + source.x];
    uint2 cell = uint2(probe % ProbeLayout.y, probe / ProbeLayout.y) * TEXELS;
#ifdef DISTANCE
    AtlasOut[cell + gtid.xy] = v.xy;
    if (gi == 0u)
        ProbeStatesOut[probe] = Backfaces * 4u > rays ? PROBE_STATE_INACTIVE : PROBE_STATE_ACTIVE;
#else
    AtlasOut[cell + gtid.xy] = v;
#endif
}
