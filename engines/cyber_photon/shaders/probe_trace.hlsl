// Photon -- irradiance probe rays.
//
// One thread per ray of the probes refreshed by this dispatch (the first
// probe and how many come as push constants, the rays per probe from
// ProbeLayout.x). Each ray finds the nearest surface and the light leaving it
// towards the probe, deterministically: the sun with
// an exact shadow ray, the emitters, and (for light bounces beyond the first)
// the probes' own light at the hit, which is how the volume gathers
// multi-bounce indirect light over successive updates. Clear glass is crossed
// (tinted), so it neither darkens the probes nor stops their visibility.
//
// Output (float4 per ray): radiance rgb, and the distance to the hit (the
// longest ray length for the sky; negative, -0.2 x t, for a back face, which
// marks a probe inside geometry).

#define PROBE_PASS
#include "scene.hlsl"

RWStructuredBuffer<float4> RayOut : register(u0, space0);

// The light leaving the surface `s` towards -v (Lambertian surfaces, with the
// metals' reflection approximated by the probes around the mirror direction).
float3 ShadeProbeHit(Surf s, float3 v)
{
    if (MaxOf(s.emit) > 0.0)
        return s.emit;
    float3 diffuse = DiffuseAlbedo(s);
    float3 f0 = SpecularF0(s.albedo, s.metal, s.ior, s.specScale);
    float3 light = float3(0.0, 0.0, 0.0);  // irradiance / pi
    float NoL = dot(s.n, SunDir.xyz);
    if (NoL > 0.0 && dot(s.ng, SunDir.xyz) > 0.0)
        light += SunIrradiance() * (NoL * INV_PI) *
                 ShadowVisibility(OffsetRay(s, SunDir.xyz), SunDir.xyz, FAR_T);
    float3 color = diffuse * light;
    if (Counts.y > 0u)
    {
        // The emitters' diffuse light (EvalBsdf's f * cos, already radiance).
        BsdfCtx c = MakeBsdfCtx(s, v);
        float3 ed;
        float3 es;
        EmittersDirect(s, c, v, true, ed, es);
        color += ed;
    }
    if (Settings.x >= 2u)
    {
        color += diffuse * ProbeLight(s.p, s.n, v);
        // Metals reflect their surroundings rather than scattering them.
        if (s.metal > 0.0)
            color += f0 * s.metal * ProbeLight(s.p, reflect(-v, s.n), v);
    }
    return color;
}

float4 TraceProbeRay(float3 origin, float3 dir)
{
    float3 throughput = float3(1.0, 1.0, 1.0);
    float travelled = 0.0;
    float3 ro = origin;
    [loop] for (uint segment = 0u; segment < 3u; ++segment)
    {
        Hit hit = TraceClosest(ro, dir);
        if (hit.obj == 0xFFFFFFFFu)
            return float4(throughput * SkyRadiance(dir), ProbeOrigin.w);
        travelled += hit.t;
        Object o = Objects[hit.obj];
        // Probe rays see the world at a coarse level of detail: a probe
        // averages everything it sees anyway.
        Surf s = BuildSurface(hit, ro, dir, false, travelled * 0.02 + 0.02);
        if (s.trans > 0.5)
        {
            throughput *= sqrt(s.albedo);
            ro = s.p + dir * (RAY_EPS * 4.0);
            continue;
        }
        if (!s.front)
            return float4(0.0, 0.0, 0.0, -0.2 * travelled);
        return float4(throughput * ShadeProbeHit(s, -dir), travelled);
    }
    return float4(0.0, 0.0, 0.0, travelled);
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint rays = ProbeLayout.x;
    uint slot = id.x / rays;  // the probe's place in this update
    if (slot >= ProbeBatch)
        return;
    uint ray = id.x - slot * rays;
    uint probe = (ProbeFirst + slot) % ProbeCounts.w;
    float3 origin = ProbePosition(ProbeCoord(probe));
    float4 result = TraceProbeRay(origin, ProbeRayDirection(ray, rays, ProbeRotation(ProbeSeed)));
    if (!IsFinite3(result.rgb))
        result.rgb = float3(0.0, 0.0, 0.0);
    RayOut[id.x] = float4(min(result.rgb, 1000.0), result.w);
}
