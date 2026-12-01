// Photon -- traced reflections for glass and mirror-like surfaces (render
// resolution).
//
// Every render pixel that shows glass or a mirror traces its reflection (and,
// for glass, the refraction) every frame through the pixel's centre. The
// shading is deterministic (MirrorReflection and GlassRadiance in scene.hlsl:
// the exact sun, the emitters, and the probes), so a mirror is sharp and
// stable on every frame. Other pixels exit at once; within an 8x8 group the
// GPU runs the trace only where at least one pixel needs it.
//
// Output (uint3, one slot per render pixel, only traced pixels written):
// radiance rgb (half), then the mirror's object (8 bits) | 1 << 8 valid |
// the reflected object (8 bits) << 9 | the frame index (15 bits) << 17. The
// frame index tells the shading pass whether a slot was traced this frame.

#include "scene.hlsl"

StructuredBuffer<uint3> GNative : register(t4, space0);
RWStructuredBuffer<uint3> ReflOut : register(u0, space0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    if (id.x >= rw || id.y >= rh)
        return;
    uint index = id.y * rw + id.x;
    GSample g = DecodeG(GNative[index]);
    // Other pixels write nothing: the shading pass checks object and frame.
    if (!g.hit || !TracedReflection(Objects[g.obj]))
        return;
    float3 eye = CamPosTime.xyz;
    float3 rd = RenderRayDir(float2(id.xy) + 0.5);
    float t = g.depth / max(dot(rd, CamFwd.xyz), 1.0e-4);
    Surf s = SurfaceFromG(g, eye + rd * t, rd);
    uint seen = NO_OBJECT;
    float3 radiance = s.trans > 0.5 ? GlassRadiance(s, rd, t, seen) : MirrorReflection(s, rd, t, seen);
    radiance = IsFinite3(radiance) ? min(radiance, 60000.0) : float3(0.0, 0.0, 0.0);
    ReflOut[index] = uint3(PackHalf2(radiance.r, radiance.g), PackHalf2(radiance.b, 0.0),
                           (g.obj & 0xFFu) | 0x100u | ((seen & 0xFFu) << 9) | ((Counts.z & 0x7FFFu) << 17));
}
