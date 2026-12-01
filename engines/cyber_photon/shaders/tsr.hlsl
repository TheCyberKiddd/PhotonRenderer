// Photon -- temporal super resolution (ADR 0039), at the screen resolution.
//
// Every frame renders its primary rays through a different sub-pixel offset
// (a Halton (2, 3) sequence, `Jitter`), at the render resolution dynamic
// resolution chose. This pass reconstructs each screen pixel from the
// current frame's samples around it and the history (the previous output,
// reprojected through the depth buffer to where this surface was on the
// previous frame's screen), so edges, shadow outlines, thin lines and
// procedural detail converge to a supersampled image over a few frames, at
// the cost of one pass instead of per-edge supersampling. In the manner of
// Unreal's TAAU / TSR:
//
//   current   Blackman-Harris-weighted 3x3 of jittered render samples
//   history   Catmull-Rom (five bilinear taps) at the reprojected position
//   rejection the history is clipped towards the current neighbourhood's
//             colour box (mean +- gamma sigma, YCoCg), so disocclusions and
//             changed lighting never ghost
//   blend     more of the current frame where a sample lands on the pixel,
//             where the history was clipped hard, and while moving fast
//
// Colours are blended tone-compressed (c / (1 + luma)) so a single bright
// sample cannot flicker through the average.

#include "common.hlsl"

StructuredBuffer<uint3> GNative : register(t0, space0);
Texture2D<float4> Hdr : register(t1, space0);        // this frame, render resolution, jittered
Texture2D<float4> HistoryIn : register(t2, space0);  // previous output, screen resolution
SamplerState LinearClamp : register(s0, space0);
RWTexture2D<float4> HistoryOut : register(u0, space0);
StructuredBuffer<Object> Objects : register(t3, space0);  // current world->local and previous local->world

float3 Compress(float3 c)
{
    return c / (1.0 + Luma(c));
}

float3 Expand(float3 c)
{
    return c / max(1.0 - Luma(c), 1.0e-4);
}

float3 ToYCoCg(float3 c)
{
    return float3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}

float3 FromYCoCg(float3 c)
{
    return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

// Moves `q` towards the box centre until it lies inside the box (clipping,
// not clamping: the hue of the history is kept while it is pulled in).
float3 ClipToBox(float3 boxMin, float3 boxMax, float3 q, out float clipped)
{
    float3 centre = 0.5 * (boxMax + boxMin);
    float3 extent = 0.5 * (boxMax - boxMin) + 1.0e-5;
    float3 v = q - centre;
    float3 a = abs(v / extent);
    float m = max(a.x, max(a.y, a.z));
    float3 result = m > 1.0 ? centre + v / m : q;
    // How far the history had to move, in tone-compressed luma-like units
    // (0..1). Small corrections are routine (a flat area's range is nearly a
    // point, and resampling the history moves it a little); only a real
    // change of what the pixel shows should hand the pixel to this frame.
    clipped = saturate((length(result - q) - 0.02) * 8.0);
    return result;
}

// Catmull-Rom history lookup from five bilinear taps.
float3 SampleHistory(float2 uv)
{
    float2 size = Screen.xy;
    float2 samplePos = uv * size;
    float2 texPos1 = floor(samplePos - 0.5) + 0.5;
    float2 f = samplePos - texPos1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 offset12 = w2 / w12;
    float2 inv = Screen.zw;
    float2 texPos0 = (texPos1 - 1.0) * inv;
    float2 texPos3 = (texPos1 + 2.0) * inv;
    float2 texPos12 = (texPos1 + offset12) * inv;
    float3 result = HistoryIn.SampleLevel(LinearClamp, float2(texPos12.x, texPos0.y), 0.0).rgb * (w12.x * w0.y);
    result += HistoryIn.SampleLevel(LinearClamp, float2(texPos0.x, texPos12.y), 0.0).rgb * (w0.x * w12.y);
    result += HistoryIn.SampleLevel(LinearClamp, texPos12, 0.0).rgb * (w12.x * w12.y);
    result += HistoryIn.SampleLevel(LinearClamp, float2(texPos3.x, texPos12.y), 0.0).rgb * (w3.x * w12.y);
    result += HistoryIn.SampleLevel(LinearClamp, float2(texPos12.x, texPos3.y), 0.0).rgb * (w12.x * w3.y);
    float wSum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(result / max(wSum, 1.0e-4), 0.0);
}

// Where world point `p` (or, for the sky, direction `dir`) was on the
// previous frame's screen, in [0, 1] UV. False behind the previous camera.
bool PreviousUv(float3 p, float3 dir, bool sky, out float2 uv)
{
    float3 v = sky ? dir : p - PrevCamPos.xyz;
    float z = dot(v, PrevCamFwd.xyz);
    uv = float2(0.0, 0.0);
    if (z <= 1.0e-4)
        return false;
    float x = dot(v, PrevCamRight.xyz) / (z * PrevCamRight.w);
    float y = dot(v, PrevCamUp.xyz) / (z * PrevCamUp.w);
    uv = float2(x * 0.5 + 0.5, 0.5 - y * 0.5);
    return true;
}

// The render samples a group of 8x8 screen pixels needs (with a one-sample
// border), loaded once: neighbouring screen pixels share most of them when
// upscaling, and the G-buffer and HDR reads dominate the pass otherwise.
// 16x16 covers render scales up to 1.5x the screen.
#define TILE 16
groupshared float4 Tile[TILE * TILE];  // tone-compressed colour in YCoCg, a depth (3e38 for the sky)

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    float2 ratio = Render.xy * Screen.zw;
    int2 tileOrigin = int2(floor(float2(gid.xy * 8u) * ratio - Jitter)) - 1;
    // Only the block this group's pixels reach: 7x7 samples at a 2x upscale,
    // 11x11 at native resolution, 15x15 at 1.5x supersampling.
    uint extent = min((uint)ceil(8.0 * max(ratio.x, ratio.y)) + 3u, (uint)TILE);
    [loop] for (uint i = gi; i < extent * extent; i += 64u)
    {
        uint lx = i % extent;
        uint ly = i / extent;
        int2 q = clamp(tileOrigin + int2(lx, ly), int2(0, 0), int2(rw - 1u, rh - 1u));
        uint gx = GNative[(uint)q.y * rw + (uint)q.x].x;
        float depth = asfloat(gx) > 0.0 ? asfloat(gx) : 3.0e38;
        Tile[ly * TILE + lx] = float4(ToYCoCg(Compress(max(Hdr.Load(int3(q, 0)).rgb, 0.0))), depth);
    }
    GroupMemoryBarrierWithGroupSync();
    if (id.x >= (uint)Screen.x || id.y >= (uint)Screen.y)
        return;

    float2 uv = (float2(id.xy) + 0.5) * Screen.zw;
    // This screen pixel's centre in render pixels; render pixel q's sample
    // sits at q + 0.5 + Jitter.
    float2 pos = uv * Render.xy;
    int2 nearest = int2(floor(pos - Jitter));
    int2 local = clamp(nearest - tileOrigin, int2(1, 1), int2(TILE - 2, TILE - 2));

    // ---- This frame: a filtered reconstruction and the neighbourhood -------
    // The filter is about one render pixel wide whatever the upscale,
    // Blackman-Harris approximated by a Gaussian as Unreal's TAAU does.
    float3 sum = float3(0.0, 0.0, 0.0);
    float weightSum = 0.0;
    // A wider reconstruction too (about two render pixels): pixels with no
    // usable history (newly revealed, off the previous screen, after a cut)
    // use it, so they come out smooth instead of showing the render grid
    // until history builds up (Unreal's TSR treats them the same way).
    float3 wideSum = float3(0.0, 0.0, 0.0);
    float wideWeightSum = 0.0;
    float bestWeight = 0.0;
    float3 m1 = float3(0.0, 0.0, 0.0);
    float3 m2 = float3(0.0, 0.0, 0.0);
    float3 boxMin = float3(1.0e9, 1.0e9, 1.0e9);
    float3 boxMax = float3(-1.0e9, -1.0e9, -1.0e9);
    float closest = 3.0e38;
    int2 closestQ = tileOrigin + local;
    float farthest = 0.0;
    int2 farthestQ = tileOrigin + local;
    // The surface this pixel itself shows: the sample nearest its centre.
    float ownDepth = 3.0e38;
    int2 ownQ = tileOrigin + local;
    float ownDistance2 = 1.0e9;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            int2 l = local + int2(dx, dy);
            float4 s = Tile[l.y * TILE + l.x];
            float2 d = float2(tileOrigin + l) + 0.5 + Jitter - pos;
            // The reconstruction filter is sized in screen pixels (radius 1.2),
            // as Unreal's TAAU does: when upscaling, a frame's samples land
            // close to only some pixels, which then take them in proportion
            // (see alpha), so a still view converges to full screen
            // resolution instead of a blur the width of a render pixel.
            float2 ds = d / ratio;
            float w = saturate(1.0 - dot(ds, ds) * (1.0 / 1.44));
            w *= w;
            float wide = saturate(1.0 - dot(d, d) * (1.0 / 6.0));
            wideSum += s.rgb * wide;
            wideWeightSum += wide;
            float3 y = s.rgb;
            sum += y * w;
            weightSum += w;
            bestWeight = max(bestWeight, w);
            m1 += y;
            m2 += y * y;
            boxMin = min(boxMin, y);
            boxMax = max(boxMax, y);
            // The nearest surface around the pixel carries its motion, so
            // edges move with the object in front.
            if (s.a < closest)
            {
                closest = s.a;
                closestQ = tileOrigin + l;
            }
            if (s.a > farthest)
            {
                farthest = s.a;
                farthestQ = tileOrigin + l;
            }
            if (dot(d, d) < ownDistance2)
            {
                ownDistance2 = dot(d, d);
                ownDepth = s.a;
                ownQ = tileOrigin + l;
            }
        }
    }
    float3 wideCurrentEarly = wideSum / max(wideWeightSum, 1.0e-4);
    // No sample near this pixel this frame: the wide reconstruction stands in
    // (it only matters where there is no history; otherwise alpha is ~0).
    float3 current = weightSum > 1.0e-3 ? sum / weightSum : wideCurrentEarly;  // YCoCg
    float3 mean = m1 * (1.0 / 9.0);
    float3 sigma = sqrt(max(m2 * (1.0 / 9.0) - mean * mean, 0.0));

    // ---- Reprojection -------------------------------------------------------
    bool reset = (Counts.w & FLAG_HISTORY_RESET) != 0u;
    float3 rd = RenderRayDir(float2(closestQ) + 0.5);
    bool sky = !(closest < 3.0e38);
    float3 p = CamPosTime.xyz + rd * (sky ? 0.0 : closest / max(dot(rd, CamFwd.xyz), 1.0e-4));
    // Stored with the output: the distance of the surface this pixel itself
    // shows (its nearest sample, not the dilated one: which surface wins the
    // dilation at a silhouette changes with every jitter phase), so the next
    // frame can tell whether its history is one of the surfaces around it.
    float distanceNow = 60000.0;
    if (ownDepth < 3.0e38)
    {
        float3 ownDir = RenderRayDir(float2(ownQ) + 0.5);
        distanceNow = min(ownDepth / max(dot(ownDir, CamFwd.xyz), 1.0e-4), 60000.0);
    }
    // The farthest surface around the pixel, where it was seen from the
    // previous camera (static surfaces; a moved object is the nearest one).
    float expectedFar = 60000.0;
    if (farthest < 3.0e38)
    {
        float3 farDir = RenderRayDir(float2(farthestQ) + 0.5);
        float3 farPoint = CamPosTime.xyz + farDir * (farthest / max(dot(farDir, CamFwd.xyz), 1.0e-4));
        expectedFar = min(length(farPoint - PrevCamPos.xyz), 60000.0);
    }
    // Objects that moved carry their own motion: the point in the object's
    // frame, placed where the object was on the previous frame.
    if (!sky)
    {
        uint obj = GObject(GNative[(uint)closestQ.y * rw + (uint)closestQ.x].x);
        if (obj != NO_OBJECT)
        {
            Object o = Objects[obj];
            float4 h = float4(p, 1.0);
            float4 local = float4(dot(o.inv0, h), dot(o.inv1, h), dot(o.inv2, h), 1.0);
            p = float3(dot(o.prev0, local), dot(o.prev1, local), dot(o.prev2, local));
        }
    }
    // The surface's motion: where it was on the previous screen minus where
    // its sample is now. Applied to this pixel's own centre, so the history
    // is read at the pixel (not at the jittered sample, which moves every
    // frame and would resample the history at a random offset).
    float2 sampleUv = (float2(closestQ) + 0.5 + Jitter) * Render.zw;
    float2 previousSampleUv;
    bool projected = PreviousUv(p, rd, sky, previousSampleUv);
    float2 prevUv = uv + (previousSampleUv - sampleUv);
    bool valid = !reset && projected && all(prevUv >= 0.0) && all(prevUv <= 1.0);
    // Disocclusion: the surface was somewhere else (or hidden) on the previous
    // frame when none of the four history texels around its position held a
    // surface this pixel's neighbourhood holds: one between the nearest
    // surface (where it was) and the farthest. A range, not the nearest alone:
    // at a silhouette the pixels beside the edge hold either surface from
    // frame to frame, and testing only the nearest would call that history
    // disoccluded every other frame, which shows as a flickering, dotted
    // outline. Four texels, so a silhouette whose history straddles two
    // surfaces is not mistaken for one.
    bool disoccluded = false;
    // The history around the surface's previous position, texel by texel:
    // only texels that held this surface (at the distance it had then) may
    // contribute, so the colour of whatever was in front of it (a silhouette
    // the camera or the object moved past) never smears into it.
    float3 matchedHistory = float3(0.0, 0.0, 0.0);
    bool allMatch = false;
    if (valid)
    {
        float expected = sky ? 60000.0 : min(length(p - PrevCamPos.xyz), 60000.0);
        float nearLimit = expected - (expected * 0.04 + 0.05);
        float farLimit = max(expectedFar, expected) * 1.04 + 0.05;
        float2 texel = prevUv * Screen.xy - 0.5;
        int2 t0 = int2(floor(texel));
        float2 f = texel - float2(t0);
        int2 last = int2(Screen.xy) - 1;
        float matchWeight = 0.0;
        uint matches = 0u;
        [unroll] for (int k = 0; k < 4; ++k)
        {
            int2 o = int2(k & 1, k >> 1);
            int2 tq = clamp(t0 + o, int2(0, 0), last);
            float4 stored = HistoryIn.Load(int3(tq, 0));
            if (stored.a >= nearLimit && stored.a <= farLimit)
            {
                float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y) + 1.0e-3;
                matchedHistory += stored.rgb * w;
                matchWeight += w;
                ++matches;
            }
        }
        disoccluded = matches == 0u;
        allMatch = matches == 4u;
        matchedHistory /= max(matchWeight, 1.0e-6);
    }

    float3 wideCurrent = wideSum / max(wideWeightSum, 1.0e-4);
    float debugClip = 0.0;
    float3 result = reset ? current : wideCurrent;
    if (valid)
    {
        // Motion in screen pixels.
        float motion = length((prevUv - uv) * Screen.xy);
        // A still view reads its own history texel. In motion, inside a
        // surface (all four texels match), the history is read with the
        // Catmull-Rom filter: a bilinear read every frame would blur the
        // history a little more each frame the camera moves, the classic
        // softness of temporal anti-aliasing in motion (Unreal's TAA and TSR
        // read their history the same way). At a silhouette only this
        // surface's texels may contribute, so it keeps the matched bilinear
        // read (the clip below removes the bicubic's overshoot).
        float3 rawHistory = allMatch && motion > 0.01 ? max(SampleHistory(prevUv), 0.0) : matchedHistory;
        float3 history = ToYCoCg(Compress(rawHistory));
        // The history may hold anything the neighbourhood holds (its full
        // colour range). A variance box (mean +- sigma) is tighter, but at an
        // upscaled edge the neighbourhood's mean leans to one side and the
        // box cuts the other side's samples away every frame, which brings
        // the stair steps back. Reprojection is exact for the camera and for
        // moved objects, so the range only has to catch changed shading and
        // newly revealed surfaces, which it does.
        float3 lo = boxMin;
        float3 hi = boxMax;
        if (disoccluded)
        {
            // Newly revealed: the history shows what was in front. Keep only
            // what this frame's neighbourhood statistics allow.
            lo = max(boxMin, mean - sigma);
            hi = min(boxMax, mean + sigma);
        }
        float clipped;
        history = ClipToBox(lo, hi, history, clipped);
        // About 16 frames of history at rest; more of the current frame where
        // a sample lands on the pixel, the history was rejected, or the image
        // moves fast (resampling the history every frame softens it).
        if (disoccluded)
            current = wideCurrent;
        // How much of this frame: in proportion to how much of it landed on
        // this pixel (up to about one frame in eight), so samples accumulate
        // at the rate they arrive whatever the upscale.
        float alpha = 0.12 * saturate(weightSum);
        debugClip = clipped;
        alpha = max(alpha, saturate(clipped) * 0.5);
        alpha = max(alpha, saturate(motion / 40.0) * 0.15);
        if (disoccluded)
            alpha = max(alpha, 0.5);
        result = lerp(history, current, alpha);
    }
    float3 color = Expand(FromYCoCg(result));
    if (!IsFinite3(color))
        color = float3(0.0, 0.0, 0.0);
    // Quality.w = frame index + 1 (PHOTON_TSR_DEBUG=<frame>): on that one
    // frame the alpha carries what this pass decided instead of the
    // distance, and present shows it.
    float debugCode = (disoccluded ? 1.0 : 0.0) + (valid ? 0.0 : 2.0) + floor(saturate(debugClip) * 15.0) * 4.0;
    HistoryOut[id.xy] = float4(min(color, 60000.0), Quality.w == Counts.z + 1u ? -1.0 - debugCode : distanceNow);
}