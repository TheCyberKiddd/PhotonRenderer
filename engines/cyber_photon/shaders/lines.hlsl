// Photon -- debug lines (ADR 0042).
//
// World-space lines drawn over the final image at the screen resolution, for
// editors and tools (physics hitboxes, bounds, gizmo guides). They are not
// part of the lit scene: nothing here touches the HDR image or the history.
//
// Each line is rasterised by one thread group walking its pixels (a DDA over
// the major axis), with the depth interpolated perspective-correctly (1/z is
// linear in screen space). Every pixel is depth-tested against the visibility
// buffer, and the line that should show there is kept with one atomic max on a
// key whose order is: visible before hidden, then nearer before farther, then
// the later line. The present pass reads the key back and blends the colour.
//
// Variants:
//   LINES_CLEAR  one thread per screen pixel: no line
//   (default)    one group per line

#include "common.hlsl"

RWStructuredBuffer<uint> LineTarget : register(u0, space0);  // screen pixels

#ifdef LINES_CLEAR

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint sw = (uint)Screen.x;
    if (id.x < sw && id.y < (uint)Screen.y)
        LineTarget[id.y * sw + id.x] = 0u;
}

#else

struct GpuLine
{
    float4 start;   // xyz world, w unused
    float4 end;
    float4 color;   // sRGB, alpha
};

StructuredBuffer<uint3> G : register(t0, space0);           // render pixels (gbuffer.hlsl)
StructuredBuffer<GpuLine> LinesIn : register(t5, space0);

#define NEAR_Z 0.02
#define MAX_STEPS 16384u

// View-space x, y and depth of a world point.
float3 ToView(float3 p)
{
    float3 v = p - CamPosTime.xyz;
    return float3(dot(v, CamRight.xyz), dot(v, CamUp.xyz), dot(v, CamFwd.xyz));
}

// Screen position (pixels, y down) of a view-space point in front of the eye;
// the inverse of RenderRayDir without the jitter.
float2 ToScreen(float3 v)
{
    float2 ndc = float2(v.x / (v.z * CamRight.w), -v.y / (v.z * CamUp.w));
    return (ndc * 0.5 + 0.5) * Screen.xy;
}

// Clips the parametric segment a + t (b - a), t in [t0, t1], to lo <= x <= hi
// along one axis (Liang-Barsky).
bool ClipAxis(float a, float b, float lo, float hi, inout float t0, inout float t1)
{
    float d = b - a;
    if (abs(d) < 1.0e-12)
        return a >= lo && a <= hi;
    float ta = (lo - a) / d;
    float tb = (hi - a) / d;
    t0 = max(t0, min(ta, tb));
    t1 = min(t1, max(ta, tb));
    return t0 <= t1;
}

// Depth of the visible surface under a screen pixel, in the visibility
// buffer's units (distance along the view axis); far for the sky.
float SceneDepth(uint2 screenPixel)
{
    uint2 rp = min(uint2((float2(screenPixel) + 0.5) * Render.xy * Screen.zw), uint2(Render.xy) - 1u);
    uint gx = G[rp.y * (uint)Render.x + rp.x].x;
    return asfloat(gx) > 0.0 ? asfloat(gx & 0xFFFFFF00u) : FAR_T;
}

void Plot(int2 pixel, float depth, uint index)
{
    if (any(pixel < 0) || pixel.x >= (int)Screen.x || pixel.y >= (int)Screen.y)
        return;
    uint2 p = uint2(pixel);
    float scene = SceneDepth(p);
    // A line lying on a surface (an outline of a box face) must stay
    // visible: the test allows a small depth-relative bias.
    bool visible = depth <= scene * 1.004 + 0.005;
    // 15 bits of nearness on a log scale (1 cm .. ~16 km).
    uint nearness = 32767u - (uint)(saturate(log2(1.0 + depth * 100.0) / 21.0) * 32767.0);
    uint key = (visible ? 0x80000000u : 0u) | (nearness << 16) | ((index + 1u) & 0xFFFFu);
    InterlockedMax(LineTarget[p.y * (uint)Screen.x + p.x], key);
}

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint gi : SV_GroupIndex)
{
    uint index = group.x;
    if (index >= Lines.x)
        return;
    GpuLine l = LinesIn[index];
    float3 a = ToView(l.start.xyz);
    float3 b = ToView(l.end.xyz);
    // Clip against the near plane in view space.
    if (a.z < NEAR_Z && b.z < NEAR_Z)
        return;
    if (a.z < NEAR_Z)
        a = lerp(a, b, (NEAR_Z - a.z) / (b.z - a.z));
    else if (b.z < NEAR_Z)
        b = lerp(b, a, (NEAR_Z - b.z) / (a.z - b.z));
    float2 sa = ToScreen(a);
    float2 sb = ToScreen(b);
    // Clip to the screen (with a pixel of margin) so a line running far off
    // screen does not spend its steps there.
    float t0 = 0.0;
    float t1 = 1.0;
    if (!ClipAxis(sa.x, sb.x, -1.0, Screen.x + 1.0, t0, t1) || !ClipAxis(sa.y, sb.y, -1.0, Screen.y + 1.0, t0, t1))
        return;
    // One pixel per column (or row) of the major axis, sampled at the pixel
    // centre: stepping by a fixed fraction instead lands two samples in one
    // pixel and skips the next whenever the positions round across a border.
    float2 delta = sb - sa;
    bool xMajor = abs(delta.x) >= abs(delta.y);
    float majorStart = xMajor ? sa.x : sa.y;
    float majorDelta = xMajor ? delta.x : delta.y;
    if (abs(majorDelta) < 1.0e-6)
    {
        majorDelta = 1.0e-6;  // a point: one pixel
    }
    float m0 = majorStart + majorDelta * t0;
    float m1 = majorStart + majorDelta * t1;
    int first = (int)floor(min(m0, m1));
    int last = (int)floor(max(m0, m1));
    uint count = min((uint)(last - first + 1), MAX_STEPS);
    int2 thick = xMajor ? int2(0, 1) : int2(1, 0);
    uint width = max(Lines.y, 1u);
    float invA = 1.0 / a.z;
    float invB = 1.0 / b.z;
    for (uint k = gi; k < count; k += 64u)
    {
        int major = first + (int)k;
        float t = clamp(((float)major + 0.5 - majorStart) / majorDelta, t0, t1);
        float2 s = lerp(sa, sb, t);
        float depth = 1.0 / lerp(invA, invB, t);
        int2 pixel = xMajor ? int2(major, (int)floor(s.y)) : int2((int)floor(s.x), major);
        Plot(pixel, depth, index);
        if (width > 1u)
            Plot(pixel + thick, depth, index);
    }
}

#endif
