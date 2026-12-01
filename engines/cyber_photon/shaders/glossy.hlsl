// Photon -- glossy reflections (glossy resolution: a fraction of the render
// resolution chosen by the quality settings).
//
// The specular light of every surface that is neither a mirror nor rough
// (polished stone, glazed ceramic, satin metal) comes from one ray along the
// lobe's dominant direction (Frostbite's fit: the mirror direction bent
// towards the normal as roughness grows), its hit shaded deterministically:
// the exact sun, the emitters and the irradiance probes (ShadeHit in
// scene.hlsl), the sky when it misses. The same input every frame, so there is
// nothing to flicker. glossy_filter.hlsl then blurs the result as wide as the
// lobe would, using the hit distance stored here.
//
// Output (uint2 per glossy pixel): radiance per unit of specular reflectance
// (half3) and the hit distance (half; 0 where nothing was traced: sky, glass,
// emitters, mirrors' own pixels are still traced so the filter has data, and
// surfaces rough enough to take the probes' light instead).

#include "scene.hlsl"

StructuredBuffer<uint3> GNative : register(t4, space0);
RWStructuredBuffer<uint2> GlossyOut : register(u0, space0);

// Roughness from which the specular light is the probes' (shade.hlsl).
#define GLOSSY_WIDE_START 0.3
#define GLOSSY_WIDE_END 0.55

// The light a glossy surface at `s` reflects towards `v`, per unit of its
// pre-integrated specular reflectance, and the distance to what it reflects.
float3 GlossyRadiance(Surf s, float3 v, float firstT, out float hitDistance)
{
    float a = s.rough * s.rough;
    float3 r = reflect(-v, s.n);
    float3 dir = normalize(lerp(s.n, r, (1.0 - a) * (sqrt(1.0 - a) + a)));
    if (dot(dir, s.ng) <= 0.0)
        dir = reflect(dir, s.ng);
    // How far the lobe spreads: rough surfaces see a blurred environment.
    float blur = saturate(s.rough * 1.6);
    float3 ro = OffsetRay(s, dir);
    Hit hit = TraceClosest(ro, dir);
    if (hit.obj == 0xFFFFFFFFu)
    {
        hitDistance = 1000.0;
        return lerp(SkyRadiance(dir), AmbientIrradiance(dir) * INV_PI, blur);
    }
    hitDistance = hit.t;
    // The lobe's cone footprint at the hit: the reflected detail is filtered
    // to it, which is also far cheaper to evaluate.
    float pixelAngle = Footprint.x * Render.x * GlossySize.z;
    Surf h = BuildSurface(hit, ro, dir, false, (firstT + hit.t) * pixelAngle * (1.0 + 8.0 * s.rough));
    float3 color = ShadeHit(h, -dir, 1.0 - blur);
    return min(ApplyFog(color, ro, dir, hit.t), float3(64.0, 64.0, 64.0));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint width = (uint)GlossySize.x;
    uint height = (uint)GlossySize.y;
    if (id.x >= width || id.y >= height)
        return;
    uint index = id.y * width + id.x;

    // The render pixel under this glossy pixel's centre.
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    uint2 n = min((uint2)((float2(id.xy) + 0.5) * Render.xy * GlossySize.zw), uint2(rw - 1u, rh - 1u));
    GSample g = DecodeG(GNative[n.y * rw + n.x]);
    float3 glossy = float3(0.0, 0.0, 0.0);
    float distance = 0.0;
    if (g.hit)
    {
        float3 eye = CamPosTime.xyz;
        float3 rd = RenderRayDir(float2(n) + 0.5);
        float firstT = g.depth / max(dot(rd, CamFwd.xyz), 1.0e-4);
        Surf first = SurfaceFromG(g, eye + rd * firstT, rd);
        bool lit = first.trans <= 0.5 && MaxOf(first.emit) <= 0.0;
        if (lit && first.rough < GLOSSY_WIDE_END)
        {
            glossy = GlossyRadiance(first, -rd, firstT, distance);
            distance = max(distance, 1.0e-3);
        }
    }
    if (!IsFinite3(glossy))
    {
        glossy = float3(0.0, 0.0, 0.0);
        distance = 0.0;
    }
    GlossyOut[index] = uint2(PackHalf2(glossy.r, glossy.g), PackHalf2(glossy.b, distance));
}
