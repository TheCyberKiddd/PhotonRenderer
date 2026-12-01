// Photon -- shading (render resolution).
//
// Every render pixel's final HDR colour, from this frame's data only:
//
//   diffuse   albedo x (probe light x contact occlusion + emitters)
//   sun       BSDF x the sun's irradiance x its analytic soft visibility
//   specular  pre-integrated reflectance x one of
//               - the traced reflection (mirrors, glass; reflect.hlsl)
//               - the filtered glossy reflection (glossy.hlsl), upsampled
//                 with edge-aware weights
//               - the probes' light around the reflection direction (rough
//                 surfaces), occluded like the diffuse light
//   emission, the sky, and exponential height fog
//
// Specular anti-aliasing: the spread of the normals around the pixel widens
// the roughness the sun's highlight is evaluated with (Kaplanyan et al.,
// "Stable Specular Highlights", 2016), so a highlight smaller than a pixel
// does not sparkle as the camera moves.
//
// The pass also finds the pixels the edge anti-aliasing must treat: a
// different object next to them, a crease (the same object with a different
// normal), or an edge seen in the same mirror or glass (another object, or a
// step in brightness: ReflectionEdge). They are appended
// to the edge list (edge.hlsl).

#include "scene.hlsl"

StructuredBuffer<uint3> GNative : register(t4, space0);
StructuredBuffer<uint2> LightVis : register(t5, space0);
StructuredBuffer<uint3> Refl : register(t6, space0);
StructuredBuffer<uint2> Glossy : register(t7, space0);
RWTexture2D<float4> HdrOut : register(u0, space0);
RWStructuredBuffer<uint> EdgeList : register(u1, space0);
RWStructuredBuffer<uint> EdgeCounter : register(u2, space0);

#define GLOSSY_WIDE_START 0.3
#define GLOSSY_WIDE_END 0.55

// The filtered glossy reflection at render pixel `q`, from the four nearest
// glossy pixels on the same surface (bilinear weights times object, normal
// and plane agreement).
float3 UpsampleGlossy(int2 q, uint obj, float3 p, float3 n, float depth, out bool found)
{
    uint gw = (uint)GlossySize.x;
    uint gh = (uint)GlossySize.y;
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    float2 gpos = (float2(q) + 0.5) * GlossySize.xy * Render.zw - 0.5;
    float2 base = floor(gpos);
    float2 f = gpos - base;
    float3 sum = float3(0.0, 0.0, 0.0);
    float weightSum = 0.0;
    float planeTolerance = 0.02 * depth + 0.01;
    [unroll] for (int k = 0; k < 4; ++k)
    {
        int2 o = int2(k & 1, k >> 1);
        int2 gq = clamp(int2(base) + o, int2(0, 0), int2(gw - 1u, gh - 1u));
        uint2 value = Glossy[(uint)gq.y * gw + (uint)gq.x];
        float2 bd = UnpackHalf2(value.y);
        if (bd.y <= 0.0)
            continue;
        uint2 rq = min((uint2)((float2(gq) + 0.5) * Render.xy * GlossySize.zw), uint2(rw - 1u, rh - 1u));
        uint3 gn = GNative[rq.y * rw + rq.x];
        if (GObject(gn.x) != obj)
            continue;
        GSample g = DecodeG(gn);
        float3 rd = RenderRayDir(float2(rq) + 0.5);
        float3 tp = CamPosTime.xyz + rd * (g.depth / max(dot(rd, CamFwd.xyz), 1.0e-4));
        if (abs(dot(tp - p, n)) > planeTolerance)
            continue;
        float facing = saturate(dot(g.normal, n));
        float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y) + 1.0e-3;
        w *= facing * facing * facing * facing;
        sum += float3(UnpackHalf2(value.x), bd.x) * w;
        weightSum += w;
    }
    found = weightSum > 1.0e-5;
    return found ? sum / weightSum : float3(0.0, 0.0, 0.0);
}

// The reflection reflect.hlsl traced for pixel `index` this frame.
bool TracedRadiance(uint index, uint obj, out float3 radiance, out uint seen)
{
    uint3 r = Refl[index];
    radiance = float3(0.0, 0.0, 0.0);
    seen = NO_OBJECT;
    bool fresh = (r.z & 0x100u) != 0u && (r.z & 0xFFu) == (obj & 0xFFu) && (r.z >> 17) == (Counts.z & 0x7FFFu);
    if (!fresh)
        return false;
    radiance = float3(UnpackHalf2(r.x), UnpackHalf2(r.y).x);
    seen = (r.z >> 9) & 0xFFu;
    return IsFinite3(radiance);
}

// True when a neighbour's traced reflection `r` (on the same mirror or glass)
// shows an edge against this pixel's (`seen`, `radiance`): another object, or
// a step in brightness of more than about 50% (a shadow, a crease or a
// pattern seen in the reflection). Such pixels get edge anti-aliasing.
bool ReflectionEdge(uint3 r, uint seen, float3 radiance)
{
    if ((r.z & 0x100u) == 0u || (r.z >> 17) != (Counts.z & 0x7FFFu))
        return false;
    if (((r.z >> 9) & 0xFFu) != seen)
        return true;
    float other = Luma(float3(UnpackHalf2(r.x), UnpackHalf2(r.y).x));
    float here = Luma(radiance);
    return abs(log2((other + 0.02) / (here + 0.02))) > 0.6;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    if (id.x >= rw || id.y >= rh)
        return;
    int2 q = int2(id.xy);
    uint index = id.y * rw + id.x;
    uint3 packed = GNative[index];
    GSample g = DecodeG(packed);
    float3 eye = CamPosTime.xyz;
    float3 rd = RenderRayDir(float2(q) + 0.5);
    uint debugView = Settings.w;

    // ---- Neighbours: edges and the normal spread ------------------------------
    const int2 kCross[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };
    uint3 nb[4];
    [unroll] for (int k = 0; k < 4; ++k)
    {
        int2 nq = clamp(q + kCross[k], int2(0, 0), int2(rw - 1u, rh - 1u));
        nb[k] = GNative[(uint)nq.y * rw + (uint)nq.x];
    }
    bool edge = false;            // a silhouette or crease
    bool reflectionEdge = false;  // only an edge seen in a mirror or glass
    float3 normals[4];
    [unroll] for (int j = 0; j < 4; ++j)
    {
        uint other = GObject(nb[j].x);
        normals[j] = g.normal;
        if (other != g.obj)
        {
            edge = true;
        }
        else if (g.hit)
        {
            float3 nn = UnpackNormal(nb[j].y);
            normals[j] = nn;
            if (dot(nn, g.normal) < 0.8)
                edge = true;  // a crease: the same object, another face
        }
    }

    float3 color;
    if (!g.hit)
    {
        color = debugView == 2u || debugView == 3u ? float3(0.0, 0.0, 0.0) : ApplyFog(g.sky, eye, rd, 1.0e4);
    }
    else
    {
        Object o = Objects[g.obj];
        float t = g.depth / max(dot(rd, CamFwd.xyz), 1.0e-4);
        float3 p = eye + rd * t;
        float3 v = -rd;
        float3 n = g.normal;
        float metal = o.emitMetal.w;
        float trans = o.mat.x;
        float ior = max(o.mat.y, 1.0);
        float specScale = o.pattern.w > 0.0 ? o.pattern.w : 1.0;
        float rough = max(g.rough, 0.02);
        float NoV = saturate(dot(n, v));

        if (debugView == 2u)
        {
            color = g.albedo;
        }
        else if (debugView == 3u)
        {
            color = n * 0.5 + 0.5;
        }
        else if (MaxOf(o.emitMetal.rgb) > 0.0)
        {
            color = o.emitMetal.rgb;
        }
        else if (trans > 0.5)
        {
            float3 traced;
            uint seen;
            bool ok = TracedRadiance(index, g.obj, traced, seen);
            color = ok ? traced : AmbientIrradiance(v) * INV_PI;
            if (ok)
            {
                // An edge seen in the same glass next door.
                [unroll] for (int m = 0; m < 4; ++m)
                {
                    int2 nq = clamp(q + kCross[m], int2(0, 0), int2(rw - 1u, rh - 1u));
                    if (GObject(nb[m].x) == g.obj && ReflectionEdge(Refl[(uint)nq.y * rw + (uint)nq.x], seen, traced))
                        reflectionEdge = true;
                }
            }
        }
        else
        {
            // Normal spread -> roughness for the sun's highlight.
            float3 du = 0.5 * (normals[0] - normals[1]);
            float3 dv = 0.5 * (normals[2] - normals[3]);
            float variance = 0.25 * (dot(du, du) + dot(dv, dv));
            float a2 = rough * rough * rough * rough;
            float roughAA = sqrt(sqrt(min(a2 + min(2.0 * variance, 0.18), 1.0)));

            uint2 lv = LightVis[index];
            float3 sunVisibility = UnpackSunVisibility(lv.x);
            float open = f16tof32(lv.y & 0xFFFFu);
            float3 diffuseAlbedo = g.albedo * (1.0 - metal);
            float3 f0 = SpecularF0(g.albedo, metal, ior, specScale);
            float3 reflectance = EnvBrdfApprox(f0, NoV, rough);
            if (debugView == 4u)
            {
                diffuseAlbedo = float3(1.0, 1.0, 1.0);
                reflectance = float3(0.0, 0.0, 0.0);
            }

            // Which specular light: traced (mirrors), glossy, or the probes'.
            float mirror = TracedReflection(o) ? 1.0 - smoothstep(0.08, 0.135, g.rough) : 0.0;
            float wide = smoothstep(GLOSSY_WIDE_START, GLOSSY_WIDE_END, rough);
            float3 specular = float3(0.0, 0.0, 0.0);
            float specularWeight = 0.0;
            if (mirror > 0.0)
            {
                float3 traced;
                uint seen;
                if (TracedRadiance(index, g.obj, traced, seen))
                {
                    specular += traced * mirror;
                    specularWeight += mirror;
                    [unroll] for (int m = 0; m < 4; ++m)
                    {
                        int2 nq = clamp(q + kCross[m], int2(0, 0), int2(rw - 1u, rh - 1u));
                        if (GObject(nb[m].x) == g.obj && ReflectionEdge(Refl[(uint)nq.y * rw + (uint)nq.x], seen, traced))
                            reflectionEdge = true;  // an edge seen in the mirror
                    }
                }
                else
                {
                    mirror = 0.0;
                }
            }
            float rest = 1.0 - mirror;
            if (rest > 0.0 && wide < 1.0)
            {
                bool found;
                float3 glossy = UpsampleGlossy(q, g.obj, p, n, g.depth, found);
                if (found)
                {
                    float w = rest * (1.0 - wide);
                    specular += glossy * w;
                    specularWeight += w;
                }
            }
            float3 light = ProbeLight(p, n, v) * open;
            float probeShare = 1.0 - specularWeight;
            if (probeShare > 0.0)
            {
                // A rough lobe sees nearly the whole hemisphere: the probes'
                // light around the normal is its integral (saves a second
                // eight-probe lookup); smoother lobes still look along the
                // reflection.
                float3 around = rough >= GLOSSY_WIDE_END ? light : ProbeLight(p, reflect(-v, n), v) * open;
                specular += around * probeShare;
            }
            color = diffuseAlbedo * light + reflectance * specular;

            // The sun. Mirrors already reflect its disc.
            float3 fd;
            float3 fs;
            SunBsdf(n, v, debugView == 4u ? float3(1.0, 1.0, 1.0) : g.albedo, roughAA, debugView == 4u ? 0.0 : metal, ior,
                    specScale, fd, fs);
            if (debugView == 4u)
                fs = float3(0.0, 0.0, 0.0);
            color += (fd + fs * (1.0 - mirror)) * SunIrradiance() * sunVisibility;

            // The emitters, with a shadow ray each.
            if (Counts.y > 0u)
            {
                Surf s = SurfaceFromG(g, p, rd);
                BsdfCtx c = MakeBsdfCtx(s, v);
                float3 ed;
                float3 es;
                EmittersDirect(s, c, v, true, ed, es);
                color += ed + es * (1.0 - mirror);
            }
        }
        if (debugView != 2u && debugView != 3u)
            color = ApplyFog(color, eye, rd, t);
    }
    if (!IsFinite3(color))
        color = float3(0.0, 0.0, 0.0);
    HdrOut[id.xy] = float4(min(max(color, 0.0), 60000.0), 1.0);

    // The edge list feeds the edge pass, which temporal upscaling replaces.
    if ((edge || reflectionEdge) && Bvh.w > 0u)
    {
        uint slot;
        InterlockedAdd(EdgeCounter[0], 1u, slot);
        if (slot < Bvh.w)
            EdgeList[slot] = id.x | (id.y << 16) | (edge ? 0u : kEdgeReflectionOnly);
    }
}
