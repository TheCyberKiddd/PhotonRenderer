// Photon -- final image. Scales the HDR image to the screen (a sharpened
// bicubic filter when the render resolution is lower, a box filter over the
// covered render pixels when it is higher: supersampling), adds bloom, applies
// the exposure, the filmic tone curve (in ACEScg primaries), the vignette, the
// statistics overlay and a dither, and writes the swapchain.

#include "common.hlsl"

Texture2D<float4> Hdr : register(t0, space0);                // render resolution
SamplerState LinearClamp : register(s0, space0);
StructuredBuffer<uint> OverlayText : register(t1, space0);  // per textLine: colour, then 4 chars per uint
StructuredBuffer<uint> FontAtlas : register(t2, space0);    // 96 glyphs x 16 rows, 4-bit alpha per pixel
Texture2D<float4> BloomTex : register(t3, space0);
StructuredBuffer<float4> Exposure : register(t4, space0);
// Editor overlays (ADR 0042): the selection mask of each screen pixel
// (selection.hlsl), the debug line kept for each screen pixel (lines.hlsl)
// and the lines themselves.
StructuredBuffer<uint> Selection : register(t5, space0);
StructuredBuffer<uint> LineTarget : register(t6, space0);

struct GpuLine
{
    float4 start;
    float4 end;
    float4 color;
};
StructuredBuffer<GpuLine> LinesIn : register(t7, space0);

// The HDR image and the bloom texture are allocated for the largest render
// size, and a frame fills only their top-left part. This maps a position in
// the frame's own pixels to texture coordinates, clamped to that part so the
// filters never read outside it.
float2 SubRectUv(Texture2D<float4> tex, float2 pos, float2 size)
{
    float w, h;
    tex.GetDimensions(w, h);
    return clamp(pos, 0.5, size - 0.5) / float2(w, h);
}

float2 HdrUv(float2 pos)
{
    return SubRectUv(Hdr, pos, Render.xy);
}

#define OVERLAY_CHARS 96
#define OVERLAY_LINE_UINTS (1 + OVERLAY_CHARS / 4)
#define GLYPH_W 8
#define GLYPH_H 16

struct VsOut
{
    float4 position : SV_Position;
};

#ifdef VERTEX
VsOut main(float2 position : TEXCOORD0)
{
    VsOut o;
    o.position = float4(position, 0.0, 1.0);
    return o;
}
#else

// ---------------------------------------------------------------------------
// Filmic tone mapping, the ACES-derived curve film-style engines use (Unreal's
// default "Filmic" tonemapper): the image is graded in the ACEScg (AP1)
// primaries, where saturated colours roll off the way film does instead of
// skewing in hue, through a parametric S-curve in log space with a soft toe
// and a long shoulder.
// ---------------------------------------------------------------------------

// Linear sRGB (D65) <-> ACEScg / AP1 (D60), with the chromatic adaptation.
static const float3x3 kSrgbToAp1 = float3x3(0.613097, 0.339523, 0.047379,
                                            0.070194, 0.916354, 0.013452,
                                            0.020616, 0.109570, 0.869815);
static const float3x3 kAp1ToSrgb = float3x3(1.704859, -0.621715, -0.083299,
                                            -0.130078, 1.140734, -0.010560,
                                            -0.023964, -0.128975, 1.153013);
static const float3 kAp1Luma = float3(0.272229, 0.674082, 0.053689);

// Curve parameters (Unreal 5's defaults): slope of the straight part, toe
// and shoulder sizes, and the clip points.
#define FILM_SLOPE 0.88
#define FILM_TOE 0.55
#define FILM_SHOULDER 0.26
#define FILM_BLACK_CLIP 0.0
#define FILM_WHITE_CLIP 0.04

float3 FilmCurve(float3 x)
{
    const float toeScale = 1.0 + FILM_BLACK_CLIP - FILM_TOE;
    const float shoulderScale = 1.0 + FILM_WHITE_CLIP - FILM_SHOULDER;
    const float inMatch = 0.18;
    const float outMatch = 0.18;
    float toeMatch;
    if (FILM_TOE > 0.8)
    {
        toeMatch = (1.0 - FILM_TOE - outMatch) / FILM_SLOPE + log10(inMatch);
    }
    else
    {
        const float bt = (outMatch + FILM_BLACK_CLIP) / toeScale - 1.0;
        toeMatch = log10(inMatch) - 0.5 * log((1.0 + bt) / (1.0 - bt)) * (toeScale / FILM_SLOPE);
    }
    const float straightMatch = (1.0 - FILM_TOE) / FILM_SLOPE - toeMatch;
    const float shoulderMatch = FILM_SHOULDER / FILM_SLOPE - straightMatch;

    float3 logColor = log10(max(x, 1.0e-10));
    float3 straight = FILM_SLOPE * (logColor + straightMatch);
    float3 toe = -FILM_BLACK_CLIP + (2.0 * toeScale) / (1.0 + exp((-2.0 * FILM_SLOPE / toeScale) * (logColor - toeMatch)));
    float3 shoulder = (1.0 + FILM_WHITE_CLIP) -
                      (2.0 * shoulderScale) / (1.0 + exp((2.0 * FILM_SLOPE / shoulderScale) * (logColor - shoulderMatch)));
    toe = logColor < toeMatch ? toe : straight;
    shoulder = logColor > shoulderMatch ? shoulder : straight;
    float3 t = saturate((logColor - toeMatch) / (shoulderMatch - toeMatch));
    t = shoulderMatch < toeMatch ? 1.0 - t : t;
    t = (3.0 - 2.0 * t) * t * t;
    return lerp(toe, shoulder, t);
}

// FilmCurve as a rational function, fitted offline over 1e-4..300 (worst
// error 1.2/255 after sRGB encoding): the same curve without the logarithms
// and exponentials, which cost about a millisecond a frame on an integrated
// GPU at 1170x800. FilmCurve stays as the reference it was fitted to.
float3 FilmCurveFast(float3 x)
{
    const float a = 9.7623729;
    const float b = 0.1147582;
    const float c = 9.5779326;
    const float d = 2.9381158;
    const float g = -0.0005911;
    return max((x * (a * x + b) + g) / (x * (c * x + d) + 1.0), 0.0);
}

float3 FilmicToneMap(float3 linearSrgb)
{
    float3 c = mul(kSrgbToAp1, max(linearSrgb, 0.0));
    // The reference rendering transform's slight desaturation before the
    // curve keeps bright saturated lights from clipping into flat primaries.
    float y = dot(c, kAp1Luma);
    c = lerp(float3(y, y, y), c, 0.96);
    c = FilmCurveFast(c);
    // ...and the display transform's after it.
    y = dot(c, kAp1Luma);
    c = lerp(float3(y, y, y), c, 0.93);
    return saturate(mul(kAp1ToSrgb, max(c, 0.0)));
}

float3 LinearToSrgb(float3 c)
{
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return float3(c.r <= 0.0031308 ? lo.r : hi.r, c.g <= 0.0031308 ? lo.g : hi.g,
                  c.b <= 0.0031308 ? lo.b : hi.b);
}

// Bicubic (Keys) upscale from five bilinear taps (the four corner taps of the
// 4x4 kernel weigh almost nothing and are dropped). `a` = -0.5 is
// Catmull-Rom; a more negative `a` deepens the negative lobes, which sharpens
// what the upscale softened at no extra cost (`RenderSettings::sharpen` maps
// 0..1 to a = -0.5..-1). The result is clamped to the taps' range, so the
// sharper kernel cannot ring into halos.
float3 SampleBicubic(float2 uv, float a)
{
    float2 size = Render.xy;
    float2 samplePos = uv * size;
    float2 texPos1 = floor(samplePos - 0.5) + 0.5;
    float2 f = samplePos - texPos1;
    float2 g = 1.0 - f;
    // Keys' kernel at the distances 1 + f, f, 1 - f and 2 - f.
    float2 w0 = a * f * g * g;
    float2 w1 = ((a + 2.0) * f - (a + 3.0)) * f * f + 1.0;
    float2 w2 = ((a + 2.0) * g - (a + 3.0)) * g * g + 1.0;
    float2 w3 = a * g * f * f;
    float2 w12 = w1 + w2;
    float2 offset12 = w2 / w12;
    float2 texPos0 = HdrUv(texPos1 - 1.0);
    float2 texPos3 = HdrUv(texPos1 + 2.0);
    float2 texPos12 = HdrUv(texPos1 + offset12);
    float3 t0 = Hdr.SampleLevel(LinearClamp, float2(texPos12.x, texPos0.y), 0.0).rgb;
    float3 t1 = Hdr.SampleLevel(LinearClamp, float2(texPos0.x, texPos12.y), 0.0).rgb;
    float3 t2 = Hdr.SampleLevel(LinearClamp, texPos12, 0.0).rgb;
    float3 t3 = Hdr.SampleLevel(LinearClamp, float2(texPos3.x, texPos12.y), 0.0).rgb;
    float3 t4 = Hdr.SampleLevel(LinearClamp, float2(texPos12.x, texPos3.y), 0.0).rgb;
    float3 result = t0 * (w12.x * w0.y) + t1 * (w0.x * w12.y) + t2 * (w12.x * w12.y) + t3 * (w3.x * w12.y) +
                    t4 * (w12.x * w3.y);
    float wSum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    result /= max(wSum, 1.0e-4);
    float3 lo = min(min(min(t0, t1), min(t2, t3)), t4);
    float3 hi = max(max(max(t0, t1), max(t2, t3)), t4);
    return clamp(result, lo, hi);
}
// The temporal output, sharpened as Unreal's TSR does after its resolve: a
// contrast-adaptive cross (strength falls where the neighbourhood already
// has contrast, so edges do not ring), clamped to the neighbourhood. The
// history itself stays unsharpened, so sharpening never accumulates.
float3 TemporalColor(uint2 p)
{
    int2 last = int2(Screen.xy) - 1;
    float3 c = Hdr.Load(int3(p, 0)).rgb;
    if (Post.z <= 0.0)
        return c;
    float3 n = Hdr.Load(int3(clamp(int2(p) + int2(0, -1), int2(0, 0), last), 0)).rgb;
    float3 s = Hdr.Load(int3(clamp(int2(p) + int2(0, 1), int2(0, 0), last), 0)).rgb;
    float3 w = Hdr.Load(int3(clamp(int2(p) + int2(-1, 0), int2(0, 0), last), 0)).rgb;
    float3 e = Hdr.Load(int3(clamp(int2(p) + int2(1, 0), int2(0, 0), last), 0)).rgb;
    float3 mn = min(c, min(min(n, s), min(w, e)));
    float3 mx = max(c, max(max(n, s), max(w, e)));
    // Contrast measured tone-compressed, so HDR highlights do not dominate.
    float lmn = Luma(mn) / (1.0 + Luma(mn));
    float lmx = Luma(mx) / (1.0 + Luma(mx));
    float headroom = saturate(min(lmn, 1.0 - lmx) / max(lmx, 1.0e-4));
    float k = -sqrt(headroom) * lerp(0.0, 0.2, saturate(Post.z));
    float3 r = (c + (n + s + w + e) * k) / (1.0 + 4.0 * k);
    return clamp(r, mn, mx);
}

float3 SceneColor(uint2 p)
{
    // Temporal super resolution already wrote a screen-resolution image.
    if ((Counts.w & FLAG_TEMPORAL) != 0u)
        return TemporalColor(p);
    if (Render.x == Screen.x && Render.y == Screen.y)
        return Hdr.Load(int3(p, 0)).rgb;
    float2 uv = (float2(p) + 0.5) * Screen.zw;
    if (Render.x < Screen.x)
        return SampleBicubic(uv, -0.5 - 0.5 * saturate(Post.z));
    // Supersampled: four bilinear taps a quarter of a screen pixel from the
    // centre average the render pixels this screen pixel covers.
    float2 pos = uv * Render.xy;
    float2 d = 0.25 * Render.xy * Screen.zw;
    float3 c = Hdr.SampleLevel(LinearClamp, HdrUv(pos + float2(-d.x, -d.y)), 0.0).rgb;
    c += Hdr.SampleLevel(LinearClamp, HdrUv(pos + float2(d.x, -d.y)), 0.0).rgb;
    c += Hdr.SampleLevel(LinearClamp, HdrUv(pos + float2(-d.x, d.y)), 0.0).rgb;
    c += Hdr.SampleLevel(LinearClamp, HdrUv(pos + float2(d.x, d.y)), 0.0).rgb;
    return c * 0.25;
}

uint OverlayChar(uint textLine, uint column)
{
    uint word = OverlayText[textLine * OVERLAY_LINE_UINTS + 1u + column / 4u];
    return (word >> ((column & 3u) * 8u)) & 0xFFu;
}

float GlyphAlpha(uint ch, int2 pixel)
{
    if (ch < 32u || ch > 127u || pixel.x < 0 || pixel.y < 0 || pixel.x >= GLYPH_W || pixel.y >= GLYPH_H)
        return 0.0;
    uint row = FontAtlas[(ch - 32u) * GLYPH_H + (uint)pixel.y];
    return (float)((row >> ((uint)pixel.x * 4u)) & 0xFu) * (1.0 / 15.0);
}

// The statistics overlay (Unreal's "stat unit" idea): text lines in the top
// left corner on a translucent panel, with a one-pixel drop shadow.
float3 DrawOverlay(float3 c, uint2 p)
{
    uint lines = Quality.y;
    // Doubled on tall (above ~1440p) screens; a shift, not an integer divide.
    int shift = Screen.y > 1500.0 ? 1 : 0;
    int2 rel = (int2(p) - int2(14, 12)) >> shift;
    if (rel.x < -4 || rel.y < -4)
        return c;
    uint column = (uint)max(rel.x, 0) / GLYPH_W;
    uint textLine = (uint)max(rel.y, 0) / GLYPH_H;
    if (textLine >= lines + 1u || column >= OVERLAY_CHARS + 1u)
        return c;
    // Panel: as wide as the longest textLine (measured on the CPU).
    uint widest = Quality.z;
    bool inPanel = rel.x >= -4 && rel.y >= -4 && rel.x < (int)(widest * GLYPH_W) + 4 &&
                   rel.y < (int)(lines * GLYPH_H) + 4;
    if (!inPanel)
        return c;
    c *= 0.35;
    if (rel.x < 0 || rel.y < 0 || textLine >= lines || column >= OVERLAY_CHARS)
        return c;
    int2 inGlyph = int2(rel.x - (int)(column * GLYPH_W), rel.y - (int)(textLine * GLYPH_H));
    uint ch = OverlayChar(textLine, column);
    float shadow = GlyphAlpha(ch, inGlyph - 1);
    float alpha = GlyphAlpha(ch, inGlyph);
    uint packed = OverlayText[textLine * OVERLAY_LINE_UINTS];
    float3 ink = float3((packed >> 16) & 0xFFu, (packed >> 8) & 0xFFu, packed & 0xFFu) * (1.0 / 255.0);
    c = lerp(c, float3(0.0, 0.0, 0.0), shadow * 0.8);
    return lerp(c, ink, alpha);
}

// The selection mask of a screen pixel (selection.hlsl): bits 0-2 the
// selected coverage, bits 3-5 the active object's, each 0..4 sub-samples.
uint SelectionMaskAt(int2 q)
{
    q = clamp(q, int2(0, 0), int2(Screen.xy) - 1);
    return Selection[(uint)q.y * (uint)Screen.x + (uint)q.x];
}

// Selection outline (ADR 0042), drawn like Blender's: a band of the given
// width around the visible silhouette of the selected objects, outside them,
// over whatever surrounds them (including objects in front). The mask is
// exact at the screen resolution with 4x sub-pixel coverage and no jitter, so
// the band is smooth and stays still: it is the mask dilated by a disc of
// the outline width (each neighbour's coverage fading over the band's outer
// pixel), minus the pixel's own coverage. The active object's band wins.
float3 DrawSelectionOutline(float3 c, uint2 p)
{
    uint own = SelectionMaskAt(int2(p));
    float ownCoverage = (float)(own & 7u) * 0.25;
    if (ownCoverage >= 1.0)
        return c;
    float width = clamp(OutlineSelected.w, 1.0, 8.0);
    int reach = (int)ceil(width + 1.0);
    float band = 0.0;
    float activeBand = 0.0;
    [loop] for (int dy = -reach; dy <= reach; ++dy)
    {
        [loop] for (int dx = -reach; dx <= reach; ++dx)
        {
            // A covered pixel's centre lies about half a pixel inside the edge,
            // so a neighbour at distance d is d - 0.5 from the silhouette.
            float fall = saturate(width + 1.0 - length(float2(dx, dy)));
            if (fall <= 0.0 || (dx == 0 && dy == 0))
                continue;
            uint m = SelectionMaskAt(int2(p) + int2(dx, dy));
            band = max(band, (float)(m & 7u) * 0.25 * fall);
            activeBand = max(activeBand, (float)((m >> 3) & 7u) * 0.25 * fall);
        }
    }
    float alpha = band * (1.0 - ownCoverage);
    if (alpha <= 0.0)
        return c;
    float3 ink = activeBand * 2.0 >= band ? OutlineActive.rgb : OutlineSelected.rgb;
    return lerp(c, ink, alpha);
}

// The debug line kept for this pixel, if any (lines.hlsl).
float3 DrawDebugLines(float3 c, uint2 p)
{
    uint key = LineTarget[p.y * (uint)Screen.x + p.x];
    if (key == 0u)
        return c;
    uint index = (key & 0xFFFFu) - 1u;
    float4 color = LinesIn[index].color;
    float alpha = color.a * ((key & 0x80000000u) != 0u ? 1.0 : OutlineActive.w);
    return lerp(c, saturate(color.rgb), saturate(alpha));
}

float4 main(VsOut input) : SV_Target0
{
    uint2 p = uint2(input.position.xy);
    float3 scene = SceneColor(p);
    if ((Counts.w & FLAG_TEMPORAL) != 0u && Quality.w == Counts.z + 1u)
    {
        // Temporal diagnostics: red disoccluded, blue no history, green how
        // hard the history was clipped, over the image's luminance.
        float code = -1.0 - Hdr.Load(int3(p, 0)).a;
        float dis = fmod(code, 2.0) >= 1.0 ? 1.0 : 0.0;
        float inval = fmod(floor(code / 2.0), 2.0);
        float clip = floor(code / 4.0) / 15.0;
        float l = Luma(scene) / (1.0 + Luma(scene));
        return float4(float3(dis, clip, inval) * 0.75 + l * 0.25, 1.0);
    }

    float3 c;
    uint debugView = Settings.w;
    if (debugView == 2u || debugView == 3u)
    {
        c = LinearToSrgb(scene);
    }
    else
    {
        float2 uv = (float2(p) + 0.5) * Screen.zw;
        // The bloom covers ceil(render / 8) texels of its texture (bloom.hlsl).
        float2 bloomSize = floor((Render.xy + 7.0) / 8.0);
        float3 bloom = BloomTex.SampleLevel(LinearClamp, SubRectUv(BloomTex, uv * bloomSize, bloomSize), 0.0).rgb;
        float exposure = Exposure[0].x * exp2(Post.x);
        float3 color = FilmicToneMap((scene + bloom * Post.y) * exposure);
        c = LinearToSrgb(color);
        // Vignette: a linear-light falloff, applied in sRGB (the gamma is ~2.2).
        float2 centred = uv - 0.5;
        c *= pow(saturate(1.0 - Post.w * dot(centred, centred)), 1.0 / 2.2);
    }
    if (Lines.z != 0u)
        c = DrawSelectionOutline(c, p);
    if (Lines.x != 0u)
        c = DrawDebugLines(c, p);
    if (Quality.y > 0u)
        c = DrawOverlay(c, p);
    // Triangular dither hides 8-bit banding in the sky and soft shadows.
    uint h = Pcg(p.x + p.y * 7919u + Counts.z * 104729u);
    float r1 = float(h & 0xFFFFu) / 65535.0;
    float r2 = float(h >> 16) / 65535.0;
    c += (r1 + r2 - 1.0) / 255.0;
    return float4(c, 1.0);
}
#endif
