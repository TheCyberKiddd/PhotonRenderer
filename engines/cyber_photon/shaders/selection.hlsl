// Photon -- the selection mask for the editor outline (ADR 0042).
//
// One thread per screen pixel traces four rays at the 4x rotated-grid
// sub-pixel positions against the selected objects only (at most 32, listed
// in the frame constants), with no temporal jitter, so the mask is exact at
// the output resolution whatever the render scale and does not move while
// the view is still. As in Blender, the outline follows the selected
// objects' whole silhouette: objects in front do not cut it, so its edges are
// exact everywhere (a cut taken from the render-resolution visibility buffer
// came out stepped and flickering).
//
// Output per pixel: bits 0-2 the selected coverage (0..4 sub-samples), bits
// 3-5 the coverage by the active object.

#include "scene.hlsl"

RWStructuredBuffer<uint> SelectionMask : register(u0, space0);

// The same view as RenderRayDir, through a screen position, without jitter.
float3 ScreenRayDir(float2 pos)
{
    float2 ndc = pos * Screen.zw * 2.0 - 1.0;
    return normalize(CamFwd.xyz + CamRight.xyz * (ndc.x * CamRight.w) - CamUp.xyz * (ndc.y * CamUp.w));
}

uint SelectedId(uint k)
{
    uint4 v = SelectedIds[k >> 2];
    uint c = k & 3u;
    return c == 0u ? v.x : (c == 1u ? v.y : (c == 2u ? v.z : v.w));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint sw = (uint)Screen.x;
    if (id.x >= sw || id.y >= (uint)Screen.y)
        return;
    // 4x rotated grid (the standard 4x MSAA pattern), in pixels.
    const float2 offsets[4] = {float2(0.375, 0.125), float2(0.875, 0.375), float2(0.125, 0.625),
                               float2(0.625, 0.875)};
    float3 eye = CamPosTime.xyz;
    uint count = min(Lines.w, 32u);
    uint covered = 0u;
    uint active = 0u;
    [unroll] for (uint s = 0u; s < 4u; ++s)
    {
        float2 pos = float2(id.xy) + offsets[s];
        float3 rd = ScreenRayDir(pos);
        float bestT = FAR_T;
        uint bestObj = 0xFFFFFFFFu;
        for (uint k = 0u; k < count; ++k)
        {
            uint i = SelectedId(k);
            if (!HitBound(Objects[i].bound, eye, rd, bestT))
                continue;
            float3 lo;
            float3 ld;
            LocalRay(i, eye, rd, lo, ld);
            float t;
            float3 n;
            if (IntersectLocal((uint)Objects[i].shape.x, lo, ld, bestT, t, n))
            {
                bestT = t;
                bestObj = i;
            }
        }
        if (bestObj == 0xFFFFFFFFu)
            continue;
        covered += 1u;
        if (((uint)Objects[bestObj].shape.y & OBJ_FLAG_ACTIVE) != 0u)
            active += 1u;
    }
    SelectionMask[id.y * sw + id.x] = covered | (active << 3);
}
