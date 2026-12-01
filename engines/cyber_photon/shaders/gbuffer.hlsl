// Photon -- render-resolution visibility and materials.
//
// One primary ray per render pixel, through the pixel's centre, every frame.
// It finds the visible surface and evaluates its procedural material with
// filtered level of detail. Nothing is jittered or accumulated: anti-aliasing
// happens inside the frame (edge.hlsl), and material detail is filtered to the
// pixel footprint (scaled by Footprint.y) so that detail finer than the pixel
// grid is averaged instead of shimmering as the camera moves.
//
// Primary rays use tile culling instead of the BVH, the compute equivalent of
// a rasteriser's binning step: each 8x8 group gathers the objects whose
// bounding spheres touch its view cone into shared memory, and its pixels test
// only those.

#include "scene.hlsl"

RWStructuredBuffer<uint3> GOut : register(u0, space0);

#define MAX_TILE_OBJECTS 256

groupshared uint TileCount;
groupshared uint TileList[MAX_TILE_OBJECTS];

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint gi : SV_GroupIndex)
{
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    bool inside = id.x < rw && id.y < rh;
    float3 eye = CamPosTime.xyz;
    uint first = Bvh.x;
    uint count = Counts.x;

    if (gi == 0u)
        TileCount = 0u;

    // ---- 1. Culling: the tile's view cone ---------------------------------
    float2 c0 = float2(group.xy * 8u);
    float2 c1 = c0 + 8.0;
    float3 axis = RenderRayDir((c0 + c1) * 0.5);
    float cosHalf = min(min(dot(axis, RenderRayDir(c0)), dot(axis, RenderRayDir(float2(c1.x, c0.y)))),
                        min(dot(axis, RenderRayDir(float2(c0.x, c1.y))), dot(axis, RenderRayDir(c1))));
    cosHalf = min(cosHalf, 0.99999);
    float sinHalf = sqrt(saturate(1.0 - cosHalf * cosHalf));
    GroupMemoryBarrierWithGroupSync();
    for (uint i = first + gi; i < count; i += 64u)
    {
        float4 b = Objects[i].bound;
        float3 v = b.xyz - eye;
        float along = dot(v, axis);
        float len2 = dot(v, v);
        bool keep = len2 <= b.w * b.w;
        if (!keep && along >= -b.w)
        {
            float perp = sqrt(max(len2 - along * along, 0.0));
            keep = cosHalf * perp - along * sinHalf <= b.w;
        }
        if (keep)
        {
            uint slot;
            InterlockedAdd(TileCount, 1u, slot);
            if (slot < MAX_TILE_OBJECTS)
                TileList[slot] = i;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!inside)
        return;

    // ---- 2. Primary ray and material ----------------------------------------
    uint index = id.y * rw + id.x;
    float3 rd = RenderRayDir(float2(id.xy) + 0.5);
    Hit hit;
    hit.t = FAR_T;
    hit.nLocal = float3(0.0, 1.0, 0.0);
    hit.obj = 0xFFFFFFFFu;
    [loop] for (uint u0 = 0u; u0 < first; ++u0)
        TestClosest(u0, eye, rd, hit);
    uint listed = min(TileCount, (uint)MAX_TILE_OBJECTS);
    [loop] for (uint k = 0u; k < listed; ++k)
        TestClosest(TileList[k], eye, rd, hit);

    if (hit.obj == 0xFFFFFFFFu)
    {
        GOut[index] = PackGSky(PrimarySky(rd));
        return;
    }
    // Ray cone footprint: the pixel's angular size at the hit distance,
    // stretched (geometric mean of the two axes) as the surface tilts away.
    Object o = Objects[hit.obj];
    float cosView = max(abs(dot(NormalToWorld(o, hit.nLocal), rd)), 0.04);
    float fw = hit.t * Footprint.x * rsqrt(cosView) * Footprint.y;
    Surf s = BuildSurface(hit, eye, rd, true, fw);
    float depth = dot(s.p - eye, CamFwd.xyz);
    GOut[index] = PackGSurface(depth, s.obj, s.n, s.albedo, s.rough);
}
