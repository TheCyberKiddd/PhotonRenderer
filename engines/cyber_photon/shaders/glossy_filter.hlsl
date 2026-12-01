// Photon -- glossy reflection filter (glossy resolution).
//
// glossy.hlsl traces one ray per pixel along each lobe's dominant direction:
// the right light, but as sharp as a mirror. A rough surface sees that light
// through a cone, so its reflection must be blurred, the more the rougher the
// surface and the further away what it reflects (a blurry reflection is
// sharp where an object touches the floor and soft further up). This pass
// does that blur, deterministically and within the frame: an edge-aware
// a-trous filter (3 x 3 taps at steps 1, 2, 4, 8 over successive passes)
// whose width per pixel is the screen size of the lobe's footprint:
//
//   radius (pixels) = hit distance * lobe angle / ((eye distance + hit distance) * pixel angle)
//
// Taps only mix pixels of the same object whose normals and planes agree, so
// the blur never crosses a silhouette. Nothing is carried between frames.
//
// Input and output: uint2 per glossy pixel, radiance (half3) and hit distance
// (half, 0 where there is no glossy light).

#include "common.hlsl"

StructuredBuffer<uint3> GNative : register(t4, space0);
StructuredBuffer<uint2> GlossyIn : register(t5, space0);
RWStructuredBuffer<uint2> GlossyOut : register(u0, space0);

cbuffer PassParams : register(b0, space0)
{
    uint StepSize;
    uint PassPad0;
    uint PassPad1;
    uint PassPad2;
};

struct Guide
{
    bool valid;
    uint obj;
    float3 p;
    float3 n;
    float depth;
    float rough;
};

Guide LoadGuide(int2 q)
{
    Guide g;
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    uint2 n = min((uint2)((float2(q) + 0.5) * Render.xy * GlossySize.zw), uint2(rw - 1u, rh - 1u));
    GSample s = DecodeG(GNative[n.y * rw + n.x]);
    g.valid = s.hit;
    g.obj = s.obj;
    float3 rd = RenderRayDir(float2(n) + 0.5);
    g.depth = s.depth;
    g.p = CamPosTime.xyz + rd * (s.depth / max(dot(rd, CamFwd.xyz), 1.0e-4));
    g.n = s.normal;
    g.rough = s.rough;
    return g;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint width = (uint)GlossySize.x;
    uint height = (uint)GlossySize.y;
    if (id.x >= width || id.y >= height)
        return;
    uint index = id.y * width + id.x;
    uint2 centre = GlossyIn[index];
    float2 rg = UnpackHalf2(centre.x);
    float2 bd = UnpackHalf2(centre.y);
    float3 value = float3(rg, bd.x);
    float hitDistance = bd.y;
    if (hitDistance <= 0.0)
    {
        GlossyOut[index] = centre;
        return;
    }
    Guide c = LoadGuide(int2(id.xy));
    if (!c.valid)
    {
        GlossyOut[index] = centre;
        return;
    }
    // The lobe's footprint on screen, in glossy pixels.
    float eyeDistance = length(c.p - CamPosTime.xyz);
    float alpha = c.rough * c.rough;
    float lobe = 1.5 * alpha;
    float pixelAngle = Footprint.x * Render.x * GlossySize.z;
    float radius = hitDistance * lobe / ((eyeDistance + hitDistance) * pixelAngle);
    float sigma = clamp(radius * 0.5, 0.0, 16.0);
    float step = (float)StepSize;
    if (sigma < 0.25 * step)
    {
        GlossyOut[index] = centre;  // this pass's taps lie outside the lobe
        return;
    }
    float invTwoSigma2 = 1.0 / (2.0 * sigma * sigma);
    float planeTolerance = 0.02 * c.depth + 0.01;

    float3 sum = value;
    float weightSum = 1.0;
    [unroll] for (int k = 0; k < 9; ++k)
    {
        if (k == 4)
            continue;
        int2 offset = int2(k % 3 - 1, k / 3 - 1);
        int2 q = int2(id.xy) + offset * (int)StepSize;
        if (q.x < 0 || q.y < 0 || q.x >= (int)width || q.y >= (int)height)
            continue;
        uint2 tap = GlossyIn[(uint)q.y * width + (uint)q.x];
        float2 trg = UnpackHalf2(tap.x);
        float2 tbd = UnpackHalf2(tap.y);
        if (tbd.y <= 0.0)
            continue;
        Guide t = LoadGuide(q);
        if (!t.valid || t.obj != c.obj)
            continue;
        float facing = saturate(dot(t.n, c.n));
        if (facing < 0.9)
            continue;
        if (abs(dot(t.p - c.p, c.n)) > planeTolerance)
            continue;
        float2 d = float2(offset) * step;
        float spline = (offset.x == 0 ? 0.5 : 0.25) * (offset.y == 0 ? 0.5 : 0.25) / 0.25;
        float w = spline * exp(-dot(d, d) * invTwoSigma2) * pow(facing, 16.0);
        sum += float3(trg, tbd.x) * w;
        weightSum += w;
    }
    float3 result = sum / weightSum;
    GlossyOut[index] = uint2(PackHalf2(result.r, result.g), PackHalf2(result.b, hitDistance));
}
