// Photon -- bloom and auto exposure at one eighth of the render size.
//
// The source is this frame's finished HDR image (after the edge
// anti-aliasing), so the glow and the metering follow the image without a
// frame of delay.
//
// Variants: DOWNSAMPLE (HDR image -> 1/8 size, log luminance in .w),
// EXPOSURE (one group averages the log luminance and adapts over time),
// BLUR_H and BLUR_V (separable Gaussian; BLUR_V writes the bloom texture the
// present pass samples with bilinear filtering).

#include "common.hlsl"

Texture2D<float4> Hdr : register(t0, space0);
StructuredBuffer<float4> BloomIn : register(t1, space0);
SamplerState LinearClamp : register(s0, space0);
RWStructuredBuffer<float4> BloomOut : register(u0, space0);
RWStructuredBuffer<float4> Exposure : register(u1, space0);
RWTexture2D<float4> BloomTex : register(u2, space0);

uint2 BloomSize()
{
    return uint2(((uint)Render.x + 7u) / 8u, ((uint)Render.y + 7u) / 8u);
}

#ifdef EXPOSURE
#define AUTO_EXPOSURE_KEY 0.18
#define AUTO_EXPOSURE_BIAS 1.5  // about +0.6 EV
groupshared float SharedSum[256];
groupshared float SharedWeight[256];

[numthreads(256, 1, 1)]
void main(uint3 tid : SV_GroupThreadID)
{
    uint2 q = BloomSize();
    uint count = q.x * q.y;
    float sum = 0.0;
    float weight = 0.0;
    for (uint i = tid.x; i < count; i += 256u)
    {
        uint y = i / q.x;
        uint x = i - y * q.x;
        // Centre-weighted metering, the way a camera meters a scene.
        float2 uv = (float2(x, y) + 0.5) / float2(q) - 0.5;
        float w = 1.0 - saturate(dot(uv, uv) * 1.6) * 0.75;
        sum += BloomIn[i].w * w;
        weight += w;
    }
    SharedSum[tid.x] = sum;
    SharedWeight[tid.x] = weight;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 128u; stride > 0u; stride >>= 1u)
    {
        if (tid.x < stride)
        {
            SharedSum[tid.x] += SharedSum[tid.x + stride];
            SharedWeight[tid.x] += SharedWeight[tid.x + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0u)
    {
        float avgLog = SharedSum[0] / max(SharedWeight[0], 1.0);
        float avgLum = exp(avgLog);
        // Middle grey (18%) at the metered average, raised by an exposure
        // bias (as Unreal's AutoExposureBias does): a sunlit scene then reads
        // bright and open instead of grey. Unreal's +1 EV washed out views
        // dominated by light ground, measured on the default level; +0.6 EV
        // keeps the lit ground near 160/255 and the shadows readable.
        float target = AUTO_EXPOSURE_KEY * AUTO_EXPOSURE_BIAS / clamp(avgLum, 0.02, 40.0);
        float4 prev = Exposure[0];
        // Exposure survives resizes and scale changes; only the first frame (or a
        // broken value) starts from scratch.
        bool reset = (Counts.w & FLAG_FIRST_FRAME) != 0u || !(prev.x > 0.0) || !(prev.x < 1.0e6);
        float current = reset ? target : prev.x;
        // Eyes adapt faster to light than to darkness.
        float speed = target < current ? Timing.y * 1.6 : Timing.y;
        float k = 1.0 - exp(-Timing.x * speed);
        Exposure[0] = float4(lerp(current, target, k), avgLum, 0.0, 0.0);
    }
}
#else

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 q = BloomSize();
    if (id.x >= q.x || id.y >= q.y)
        return;
    uint index = id.y * q.x + id.x;
#ifdef DOWNSAMPLE
    // Sixteen bilinear taps cover the 8x8 output block (each tap averages 2x2).
    // The HDR image is allocated for the largest render size and this frame
    // fills its top-left part: tap centres stay inside that part.
    float2 hdrSize;
    Hdr.GetDimensions(hdrSize.x, hdrSize.y);
    float3 sum = float3(0.0, 0.0, 0.0);
    float logSum = 0.0;
    [unroll] for (uint y = 0u; y < 4u; ++y)
    {
        [unroll] for (uint x = 0u; x < 4u; ++x)
        {
            float2 pos = float2(id.xy * 8u + uint2(x, y) * 2u) + 1.0;
            float2 uv = clamp(pos, 1.0, max(Render.xy - 1.0, 1.0)) / hdrSize;
            float3 c = max(Hdr.SampleLevel(LinearClamp, uv, 0.0).rgb, 0.0);
            if (!IsFinite3(c))
                c = float3(0.0, 0.0, 0.0);
            float l = Luma(c);
            logSum += log(max(l, 1.0e-4));
            // Tame single-pixel fireflies so they cannot bloom into blobs.
            sum += c * (1.0 / (1.0 + l * 0.05));
        }
    }
    BloomOut[index] = float4(sum / 16.0, logSum / 16.0);
#else
    float3 sum = float3(0.0, 0.0, 0.0);
    float wSum = 0.0;
    const float sigma = 3.0;
    [unroll] for (int k = -8; k <= 8; ++k)
    {
#ifdef BLUR_H
        int2 p = int2(clamp((int)id.x + k, 0, (int)q.x - 1), (int)id.y);
#else
        int2 p = int2((int)id.x, clamp((int)id.y + k, 0, (int)q.y - 1));
#endif
        float w = exp(-(float)(k * k) / (2.0 * sigma * sigma));
        sum += BloomIn[(uint)p.y * q.x + (uint)p.x].rgb * w;
        wSum += w;
    }
#ifdef BLUR_H
    BloomOut[index] = float4(sum / wSum, BloomIn[index].w);
#else
    BloomTex[id.xy] = float4(sum / wSum, 1.0);
#endif
#endif
}
#endif
