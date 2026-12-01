// Photon -- the irradiance probe volume (dynamic diffuse global illumination).
//
// A regular grid of probes covers the scene. Each probe keeps, in octahedral
// maps, the diffuse light arriving from every direction (cosine-weighted
// radiance: irradiance / pi, the same "demodulated" quantity the diffuse
// albedo multiplies) and the mean and mean square distance to the nearest
// surface in every direction. A surface reads the eight probes around it,
// weighted by trilinear interpolation, by which side of the surface each
// probe lies on, and by a Chebyshev test against the distance moments, so
// light does not leak through walls (Majercik et al., "Dynamic Diffuse Global
// Illumination with Ray-Traced Irradiance Fields", JCGT 2019; the scheme of
// NVIDIA's RTXGI and of Unreal's and Frostbite's probe volumes).
//
// The probes live in world space and are refreshed a share at a time
// (probe_trace.hlsl, probe_blend.hlsl). Moving the camera never changes them,
// so what a pixel receives depends only on where it is: the image is the
// same whether the view moves or not, and noise free on every frame.
//
// The including file declares nothing for the read side; PROBE_WRITE leaves
// the sampled resources out (the blend pass writes them as UAVs).

#define PROBE_IRRADIANCE_TEXELS 8.0     // per probe, a one-texel border around 6 x 6
#define PROBE_IRRADIANCE_INTERIOR 6.0
#define PROBE_DISTANCE_TEXELS 16.0      // a one-texel border around 14 x 14
#define PROBE_DISTANCE_INTERIOR 14.0
#define PROBE_STATE_NEW 0u              // never updated: no history to blend with
#define PROBE_STATE_ACTIVE 1u
#define PROBE_STATE_INACTIVE 2u         // inside geometry: never read

// Octahedral map of the unit sphere onto [-1, 1]^2.
float2 OctEncode(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 e = n.xy;
    if (n.z < 0.0)
        e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return e;
}

float3 OctDecode(float2 e)
{
    float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
    float t = saturate(-n.z);
    n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
    return normalize(n);
}

int3 ProbeCoord(uint index)
{
    uint nx = ProbeCounts.x;
    uint ny = ProbeCounts.y;
    return int3(index % nx, (index / nx) % ny, index / (nx * ny));
}

uint ProbeIndex(int3 c)
{
    return (uint)c.x + ProbeCounts.x * ((uint)c.y + ProbeCounts.y * (uint)c.z);
}

float3 ProbePosition(int3 c)
{
    return ProbeOrigin.xyz + float3(c) * ProbeSpacing.xyz;
}

// Top-left texel of probe `index`'s cell in an atlas of `texels`-sized cells.
float2 ProbeCell(uint index, float texels)
{
    uint row = ProbeLayout.y;
    return float2(index % row, index / row) * texels;
}

#ifdef PROBE_PASS
// Per-dispatch parameters of the probe update passes (push constants).
cbuffer ProbePass : register(b0, space0)
{
    uint ProbeFirst;   // first probe of this update (wraps around the volume)
    uint ProbeBatch;   // probes in this update
    uint ProbeSeed;    // picks the update's random ray rotation
    uint ProbeKeep;    // asfloat: weight of the old value in the blend (0: start afresh)
};
#endif

// A uniformly random rotation from a seed (Shoemake's quaternion method).
float3x3 ProbeRotation(uint seed)
{
    float u1 = (float)(Pcg(seed * 3u + 1u) >> 8) * (1.0 / 16777216.0);
    float u2 = (float)(Pcg(seed * 3u + 2u) >> 8) * (1.0 / 16777216.0);
    float u3 = (float)(Pcg(seed * 3u + 3u) >> 8) * (1.0 / 16777216.0);
    float s1 = sqrt(1.0 - u1);
    float s2 = sqrt(u1);
    float x = s1 * sin(TWO_PI * u2);
    float y = s1 * cos(TWO_PI * u2);
    float z = s2 * sin(TWO_PI * u3);
    float w = s2 * cos(TWO_PI * u3);
    return float3x3(1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y - w * z), 2.0 * (x * z + w * y),
                    2.0 * (x * y + w * z), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z - w * x),
                    2.0 * (x * z - w * y), 2.0 * (y * z + w * x), 1.0 - 2.0 * (x * x + y * y));
}

// Ray `ray` of `count` of an update: a spherical Fibonacci set (evenly spread
// over the sphere) turned by the update's random rotation, so successive
// updates sample new directions and their blend converges to the integral.
float3 ProbeRayDirection(uint ray, uint count, float3x3 rotation)
{
    float i = (float)ray + 0.5;
    float phi = TWO_PI * frac(i * 0.6180339887498949);
    float cosTheta = 1.0 - 2.0 * i / (float)count;
    float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
    float3 d = float3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
    return normalize(mul(rotation, d));
}

#ifndef PROBE_WRITE

Texture2D<float4> ProbeIrradianceAtlas : register(t20, space0);
Texture2D<float2> ProbeDistanceAtlas : register(t21, space0);
StructuredBuffer<uint> ProbeStates : register(t22, space0);
SamplerState ProbeSampler : register(s3, space0);

float2 ProbeAtlasUv(uint index, float3 dir, float texels, float interior, float2 atlasSize)
{
    // The interior spans [cell + 1, cell + 1 + interior]; at its edges the
    // bilinear filter blends with the border, which repeats the texels the
    // octahedral map wraps to, so lookups are seamless.
    float2 oct = OctEncode(dir) * 0.5 + 0.5;
    return (ProbeCell(index, texels) + 1.0 + oct * interior) / atlasSize;
}

// The diffuse light (irradiance / pi) reaching a surface at `p` with normal
// `n`, seen from direction `v` (towards the eye or the previous vertex).
// Outside the volume the environment's SH irradiance takes over smoothly.
float3 ProbeLight(float3 p, float3 n, float3 v)
{
    float3 ambient = AmbientIrradiance(n) * INV_PI;
    if (ProbeCounts.w == 0u)
        return ambient;
    // Lift the lookup off the surface (towards its normal and the viewer), so
    // probes just behind the surface do not see it as an occluder.
    float3 biased = p + n * ProbeSpacing.w + v * ProbeParams.x;
    float3 rel = (biased - ProbeOrigin.xyz) / ProbeSpacing.xyz;
    float3 last = float3(ProbeCounts.xyz) - 1.0;
    // Fade to the ambient light over one probe spacing outside the grid.
    float3 outside = max(max(-rel, rel - last), 0.0);
    float edge = saturate(1.0 - max(outside.x, max(outside.y, outside.z)));
    if (edge <= 0.0)
        return ambient;
    float3 clamped = clamp(rel, 0.0, last);
    int3 base = (int3)min(floor(clamped), max(last - 1.0, 0.0));
    float3 alpha = saturate(clamped - float3(base));

    float3 sum = float3(0.0, 0.0, 0.0);
    float weightSum = 0.0;
    [unroll] for (uint i = 0u; i < 8u; ++i)
    {
        int3 offset = int3(i & 1u, (i >> 1) & 1u, (i >> 2) & 1u);
        int3 coord = min(base + offset, (int3)last);
        uint index = ProbeIndex(coord);
        if (ProbeStates[index] == PROBE_STATE_INACTIVE)
            continue;
        float3 probe = ProbePosition(coord);
        float3 trilinear = lerp(1.0 - alpha, alpha, float3(offset));
        float weight = 1.0;

        // Probes behind the surface count less (smoothly, so a probe exactly
        // in its plane does not switch on and off).
        float3 toProbe = probe - p;
        float toProbeLength = length(toProbe);
        float facing = toProbeLength > 1.0e-4 ? (dot(toProbe / toProbeLength, n) + 1.0) * 0.5 : 1.0;
        weight *= facing * facing + 0.2;

        // Visibility: can the probe see the (biased) point? The distance
        // moments in its direction give a Chebyshev upper bound.
        float3 fromProbe = biased - probe;
        float distance = length(fromProbe);
        float3 direction = distance > 1.0e-5 ? fromProbe / distance : n;
        float2 moments = ProbeDistanceAtlas.SampleLevel(
            ProbeSampler, ProbeAtlasUv(index, direction, PROBE_DISTANCE_TEXELS, PROBE_DISTANCE_INTERIOR,
                                       ProbeAtlas.zw), 0.0);
        float mean = moments.x;
        float variance = abs(moments.x * moments.x - moments.y);
        if (distance > mean)
        {
            float d = distance - mean;
            float chebyshev = variance / (variance + d * d);
            weight *= max(chebyshev * chebyshev * chebyshev, 0.05);
        }
        weight = max(weight, 1.0e-6);
        // Crush tiny weights so a barely visible probe cannot tint the result.
        const float crush = 0.2;
        if (weight < crush)
            weight *= weight * weight / (crush * crush);
        weight *= trilinear.x * trilinear.y * trilinear.z;

        float3 irradiance = ProbeIrradianceAtlas.SampleLevel(
            ProbeSampler, ProbeAtlasUv(index, n, PROBE_IRRADIANCE_TEXELS, PROBE_IRRADIANCE_INTERIOR,
                                       ProbeAtlas.xy), 0.0).rgb;
        sum += irradiance * weight;
        weightSum += weight;
    }
    float3 light = weightSum > 1.0e-5 ? sum / weightSum : ambient;
    return lerp(ambient, light, edge);
}

#endif
