#include "photon_shaders.h"  // generated: precompiled shader bytecode

#include <cyber/core/error.h>
#include <cyber/memory/heap_allocator.h>
#include <cyber/memory/span.h>
#include <cyber/photon/live_renderer.h>
#include <cyber/platform/filesystem.h>
#include <cyber/rhi/binding.h>
#include <cyber/rhi/buffer.h>
#include <cyber/rhi/pipeline.h>
#include <cyber/rhi/render_pass.h>
#include <cyber/rhi/resource_state.h>
#include <cyber/rhi/sampler.h>
#include <cyber/rhi/shader.h>
#include <cyber/rhi/texture.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cyber::photon
{

using cyber::memory::Byte;
using cyber::memory::Span;
using cyber::rhi::BindGroupLayoutEntry;
using cyber::rhi::BindingType;
using cyber::rhi::BufferUsage;
using cyber::rhi::ResourceState;
using cyber::rhi::ShaderStage;

namespace
{

constexpr std::uint32_t kMaxObjects = 256;
constexpr std::uint32_t kMaxLights = 16;
constexpr std::uint64_t kConstantBytes = 768;

constexpr std::uint32_t kFlagFog = 1u;
constexpr std::uint32_t kFlagAnimated = 4u;
constexpr std::uint32_t kFlagReset = 8u;
constexpr std::uint32_t kFlagFirstFrame = 16u;
constexpr std::uint32_t kFlagCameraMoved = 32u;
constexpr std::uint32_t kFlagProbesReset = 64u;
constexpr std::uint32_t kFlagTemporal = 128u;
constexpr std::uint32_t kFlagHistoryReset = 256u;
// Jitter phases of temporal super resolution (Halton 2, 3): enough distinct
// sub-pixel positions for a 2x upscale to cover every screen pixel.
constexpr std::uint32_t kJitterPhases = 16;
// The lowest render resolution, as a fraction of the screen per axis.
constexpr float kMinScreenScale = 0.4f;
// Under temporal upscaling, procedural detail is filtered to this many screen
// pixels (the history's jitter resolves the rest).
constexpr float kTemporalMaterialFootprint = 1.0f;

// Stage stamps: start, after the probes, after visibility, after shading,
// after the edge anti-aliasing, after bloom, end.
constexpr std::uint32_t kQueriesPerFrame = 7;
// Each frame slot holds the stage stamps, then one stamp per profiled pass and
// one that ends the last pass.
constexpr std::uint32_t kQueriesPerSlot = kQueriesPerFrame + kMaxProfiledPasses + 1;
constexpr std::uint32_t kGlyphWidth = 8;
constexpr std::uint32_t kGlyphHeight = 16;
constexpr std::uint32_t kGlyphCount = 96;
constexpr std::uint64_t kFontBytes = std::uint64_t{kGlyphCount} * kGlyphHeight * 4;
constexpr std::uint64_t kOverlayBytes = std::uint64_t{kOverlayLines} * kOverlayLineWords * 4;

// The largest render resolution any device allocates (4K): supersampling is
// limited so that a large screen cannot exhaust video memory.
constexpr double kMaxRenderPixels = 3840.0 * 2160.0;
// The edge list holds a quarter of the render pixels; a frame with more edge
// pixels (a dense, distant forest of thin objects) leaves the rest as they are.
constexpr std::uint32_t kEdgeShare = 4;

// Irradiance probes: 64 to an atlas row; 8 x 8 irradiance texels and 16 x 16
// distance texels per probe (one-texel borders); 6 x 6 and 14 x 14 interior.
constexpr std::uint32_t kProbesPerRow = 64;
constexpr std::uint32_t kProbeIrradianceTexels = 8;
constexpr std::uint32_t kProbeDistanceTexels = 16;
constexpr std::uint32_t kProbeIrradianceInterior = 6;
constexpr std::uint32_t kProbeDistanceInterior = 14;
// Seconds over which the probes forget old light while it changes.
constexpr float kProbeMemorySeconds = 0.5f;

// Mirrors `cbuffer Frame` in common.hlsl.
struct alignas(16) GpuConstants
{
    float camPosTime[4];
    float camRight[4];
    float camUp[4];
    float camFwd[4];
    float sunDir[4];
    float sunRadiance[4];
    float render[4];
    float screen[4];
    float glossy[4];
    float footprint[4];
    std::uint32_t counts[4];
    std::uint32_t settings[4];
    std::uint32_t bvh[4];
    float fog[4];
    float post[4];
    float timing[4];
    std::uint32_t quality[4];
    float probeOrigin[4];
    float probeSpacing[4];
    std::uint32_t probeCounts[4];
    std::uint32_t probeLayout[4];
    float probeParams[4];
    float probeAtlas[4];
    float ambient[9][4];  // SH irradiance of the environment (cosine-convolved)
    float prevCamPos[4];  // the previous frame's camera (temporal reprojection)
    float prevCamRight[4];
    float prevCamUp[4];
    float prevCamFwd[4];
    float outlineSelected[4];  // editor overlays (ADR 0042)
    float outlineActive[4];
    std::uint32_t lines[4];
    std::uint32_t selectedIds[8][4];  // up to 32 selected objects (selection.hlsl)
};
static_assert(sizeof(GpuConstants) <= kConstantBytes, "constants exceed their buffer");
static_assert(sizeof(GpuConstants) == 752, "GpuConstants must match common.hlsl");

// Mirrors `struct GpuLine` in lines.hlsl and present.hlsl.
struct alignas(16) GpuLine
{
    float start[4];
    float end[4];
    float color[4];
};
static_assert(sizeof(GpuLine) == 48, "GpuLine must match lines.hlsl");

struct alignas(16) GpuObject
{
    float inv[3][4];
    float prev[3][4];
    float bound[4];
    float shape[4];
    float baseRough[4];
    float emitMetal[4];
    float mat[4];
    float pattern[4];
};
static_assert(sizeof(GpuObject) == 192, "GpuObject must match common.hlsl");

struct GpuNode
{
    float bmin[3];
    std::uint32_t leftFirst;
    float bmax[3];
    std::uint32_t count;
};
static_assert(sizeof(GpuNode) == 32, "GpuNode must match scene.hlsl");
constexpr std::uint32_t kMaxNodes = 2 * kMaxObjects;

struct alignas(16) GpuLight
{
    float posRadius[4];
    float emission[4];
};

constexpr std::uint64_t kObjectsOffset = kConstantBytes;
constexpr std::uint64_t kLightsOffset = kObjectsOffset + sizeof(GpuObject) * kMaxObjects;
constexpr std::uint64_t kSkyOffset = kLightsOffset + sizeof(GpuLight) * kMaxLights;
constexpr std::uint64_t kSkyBytes = std::uint64_t{kSkyLutWidth} * kSkyLutHeight * 16;
constexpr std::uint64_t kNodesOffset = kSkyOffset + kSkyBytes;
constexpr std::uint64_t kOverlayOffset = kNodesOffset + sizeof(GpuNode) * kMaxNodes;
constexpr std::uint64_t kLinesOffset = kOverlayOffset + kOverlayBytes;
constexpr std::uint64_t kStagingBytes = kLinesOffset + sizeof(GpuLine) * kMaxDebugLines;

void Fail(const char* what, const cyber::core::Error& error)
{
    std::fprintf(stderr, "photon: %s failed: %s (%s)\n", what,
                 cyber::core::ErrorCodeName(error.code),
                 error.message != nullptr ? error.message : "no diagnostic");
}

// The radical inverse of `index` in `base`: the Halton sequence, in [0, 1).
float Halton(std::uint32_t index, std::uint32_t base) noexcept
{
    float result = 0.0f;
    float f = 1.0f;
    while (index > 0)
    {
        f /= static_cast<float>(base);
        result += f * static_cast<float>(index % base);
        index /= base;
    }
    return result;
}

void Set4(float out[4], Vec3 v, float w) noexcept
{
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
    out[3] = w;
}

BindGroupLayoutEntry Entry(std::uint32_t binding, BindingType type, std::uint32_t reg)
{
    BindGroupLayoutEntry entry{};
    entry.binding = binding;
    entry.type = type;
    entry.visibility = cyber::rhi::kAllShaderStages;
    entry.shaderRegister = reg;
    return entry;
}

Span<const Byte> Bytes(const void* data, std::size_t size) noexcept
{
    return Span<const Byte>(static_cast<const Byte*>(data), size);
}

// ---- Bind group layouts (binding order = the order of the Bind lists) ----
constexpr BindingType U = BindingType::UniformBuffer;
constexpr BindingType R = BindingType::ReadOnlyStorageBuffer;
constexpr BindingType W = BindingType::StorageBuffer;
constexpr BindingType T = BindingType::SampledTexture;
constexpr BindingType TW = BindingType::StorageTexture;
constexpr BindingType S = BindingType::Sampler;

// Probe rays: objects, lights, sky, BVH, noise + wrap sampler, the probes
// themselves + clamp sampler -> rays.
const BindGroupLayoutEntry kProbeTraceLayout[] = {
    Entry(0, U, 1),  Entry(1, R, 0),  Entry(2, R, 1),  Entry(3, R, 2),
    Entry(4, R, 3),  Entry(5, T, 12), Entry(6, S, 1),  Entry(7, T, 20),
    Entry(8, T, 21), Entry(9, R, 22), Entry(10, S, 3), Entry(11, W, 0),
};
const BindGroupLayoutEntry kProbeBlendIrradianceLayout[] = {
    Entry(0, U, 1), Entry(1, R, 0), Entry(2, TW, 0), Entry(3, W, 2), Entry(4, W, 3),
};
const BindGroupLayoutEntry kProbeBlendDistanceLayout[] = {
    Entry(0, U, 1), Entry(1, R, 0), Entry(2, TW, 1), Entry(3, W, 2), Entry(4, W, 3),
};
const BindGroupLayoutEntry kGbufferLayout[] = {
    Entry(0, U, 1), Entry(1, R, 0), Entry(2, R, 2), Entry(3, T, 12), Entry(4, S, 1), Entry(5, W, 0),
};
const BindGroupLayoutEntry kLightVisLayout[] = {
    Entry(0, U, 1),
    Entry(1, R, 0),
    Entry(2, R, 4),
    Entry(3, W, 0),
};
// Traced reflections and glossy reflections: everything a secondary hit needs.
const BindGroupLayoutEntry kTracedLayout[] = {
    Entry(0, U, 1),   Entry(1, R, 0),  Entry(2, R, 1),  Entry(3, R, 2),  Entry(4, R, 3),
    Entry(5, R, 4),   Entry(6, T, 12), Entry(7, S, 1),  Entry(8, T, 20), Entry(9, T, 21),
    Entry(10, R, 22), Entry(11, S, 3), Entry(12, W, 0),
};
const BindGroupLayoutEntry kGlossyFilterLayout[] = {
    Entry(0, U, 1),
    Entry(1, R, 4),
    Entry(2, R, 5),
    Entry(3, W, 0),
};
const BindGroupLayoutEntry kShadeLayout[] = {
    Entry(0, U, 1),  Entry(1, R, 0),   Entry(2, R, 1),   Entry(3, R, 2),
    Entry(4, R, 3),  Entry(5, R, 4),   Entry(6, R, 5),   Entry(7, R, 6),
    Entry(8, R, 7),  Entry(9, T, 20),  Entry(10, T, 21), Entry(11, R, 22),
    Entry(12, S, 3), Entry(13, TW, 0), Entry(14, W, 1),  Entry(15, W, 2),
};
const BindGroupLayoutEntry kEdgeArgsLayout[] = {
    Entry(0, U, 1),
    Entry(1, W, 1),
    Entry(2, W, 2),
};
const BindGroupLayoutEntry kEdgeAaLayout[] = {
    Entry(0, U, 1),  Entry(1, R, 0),   Entry(2, R, 1),   Entry(3, R, 2),   Entry(4, R, 3),
    Entry(5, R, 4),  Entry(6, R, 5),   Entry(7, T, 8),   Entry(8, R, 10),  Entry(9, T, 12),
    Entry(10, S, 1), Entry(11, T, 20), Entry(12, T, 21), Entry(13, R, 22), Entry(14, S, 3),
    Entry(15, W, 1), Entry(16, W, 3),  Entry(17, R, 6),
};
const BindGroupLayoutEntry kEdgeResolveLayout[] = {
    Entry(0, U, 1),
    Entry(1, R, 9),
    Entry(2, W, 1),
    Entry(3, TW, 4),
};
// Temporal super resolution: G-buffer, this frame's HDR image, the history
// (read), sampler, the history (written), the objects (their motion).
const BindGroupLayoutEntry kTsrLayout[] = {
    Entry(0, U, 1), Entry(1, R, 0),  Entry(2, T, 1), Entry(3, T, 2),
    Entry(4, S, 0), Entry(5, TW, 0), Entry(6, R, 3),
};
const BindGroupLayoutEntry kBloomLayout[] = {
    Entry(0, U, 1), Entry(1, T, 0), Entry(2, R, 1),  Entry(3, S, 0),
    Entry(4, W, 0), Entry(5, W, 1), Entry(6, TW, 2),
};
const BindGroupLayoutEntry kPresentLayout[] = {
    Entry(0, U, 1), Entry(1, T, 0), Entry(2, R, 1), Entry(3, R, 2), Entry(4, T, 3),
    Entry(5, R, 4), Entry(6, S, 0), Entry(7, R, 5), Entry(8, R, 6), Entry(9, R, 7),
};
// Debug lines (ADR 0042): clear the screen target; rasterise the lines
// (G-buffer for the depth test, the lines) into it.
// Selection mask (ADR 0042): objects -> the mask.
const BindGroupLayoutEntry kSelectionLayout[] = {
    Entry(0, U, 1),
    Entry(1, R, 0),
    Entry(2, W, 0),
};
const BindGroupLayoutEntry kLinesClearLayout[] = {
    Entry(0, U, 1),
    Entry(1, W, 0),
};
const BindGroupLayoutEntry kLinesDrawLayout[] = {
    Entry(0, U, 1),
    Entry(1, R, 0),
    Entry(2, R, 5),
    Entry(3, W, 0),
};

template <std::size_t N>
constexpr std::uint32_t CountOf(const BindGroupLayoutEntry (&)[N]) noexcept
{
    return static_cast<std::uint32_t>(N);
}

struct BvhItem
{
    Vec3 lo;
    Vec3 hi;
    Vec3 centroid;
    std::uint32_t sceneIndex;
};

// World AABB of a bounded shape: every bounded shape fits the local unit cube.
BvhItem MakeBvhItem(const SceneObject& object, std::uint32_t sceneIndex)
{
    const Affine m = ObjectToWorld(object);
    BvhItem item{};
    float lo[3];
    float hi[3];
    for (int row = 0; row < 3; ++row)
    {
        const float extent =
            std::fabs(m.m[row][0]) + std::fabs(m.m[row][1]) + std::fabs(m.m[row][2]);
        lo[row] = m.m[row][3] - extent;
        hi[row] = m.m[row][3] + extent;
    }
    item.lo = V3(lo[0], lo[1], lo[2]);
    item.hi = V3(hi[0], hi[1], hi[2]);
    item.centroid = (item.lo + item.hi) * 0.5f;
    item.sceneIndex = sceneIndex;
    return item;
}

float Axis(Vec3 v, int axis) noexcept
{
    return axis == 0 ? v.x : (axis == 1 ? v.y : v.z);
}

float HalfArea(Vec3 lo, Vec3 hi) noexcept
{
    const Vec3 d = hi - lo;
    return d.x * d.y + d.y * d.z + d.z * d.x;
}

Vec3 Min3(Vec3 a, Vec3 b) noexcept
{
    return V3(std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z));
}

Vec3 Max3(Vec3 a, Vec3 b) noexcept
{
    return V3(std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z));
}

// Builds node `index` over items [begin, end) with the surface area heuristic
// over sorted centroids on every axis. Leaves hold at most two objects.
void BuildBvh(std::vector<BvhItem>& items, std::vector<GpuNode>& nodes, std::uint32_t index,
              std::uint32_t begin, std::uint32_t end, std::uint32_t firstSlot)
{
    Vec3 lo = items[begin].lo;
    Vec3 hi = items[begin].hi;
    Vec3 clo = items[begin].centroid;
    Vec3 chi = items[begin].centroid;
    for (std::uint32_t i = begin + 1; i < end; ++i)
    {
        lo = Min3(lo, items[i].lo);
        hi = Max3(hi, items[i].hi);
        clo = Min3(clo, items[i].centroid);
        chi = Max3(chi, items[i].centroid);
    }
    GpuNode node{};
    node.bmin[0] = lo.x;
    node.bmin[1] = lo.y;
    node.bmin[2] = lo.z;
    node.bmax[0] = hi.x;
    node.bmax[1] = hi.y;
    node.bmax[2] = hi.z;
    const std::uint32_t count = end - begin;
    if (count <= 2)
    {
        node.leftFirst = firstSlot + begin;
        node.count = count;
        nodes[index] = node;
        return;
    }

    int bestAxis = 0;
    std::uint32_t bestSplit = begin + count / 2;
    float bestCost = 3.4e38f;
    for (int axis = 0; axis < 3; ++axis)
    {
        if (Axis(chi, axis) - Axis(clo, axis) <= 1.0e-6f)
            continue;
        std::sort(items.begin() + begin, items.begin() + end,
                  [axis](const BvhItem& a, const BvhItem& b)
                  { return Axis(a.centroid, axis) < Axis(b.centroid, axis); });
        float leftArea[kMaxObjects];
        Vec3 l0 = items[begin].lo;
        Vec3 l1 = items[begin].hi;
        for (std::uint32_t i = begin; i < end; ++i)
        {
            l0 = Min3(l0, items[i].lo);
            l1 = Max3(l1, items[i].hi);
            leftArea[i - begin] = HalfArea(l0, l1);
        }
        Vec3 r0 = items[end - 1].lo;
        Vec3 r1 = items[end - 1].hi;
        for (std::uint32_t i = end - 1; i > begin; --i)
        {
            r0 = Min3(r0, items[i].lo);
            r1 = Max3(r1, items[i].hi);
            const std::uint32_t leftCount = i - begin;
            const float cost = leftArea[leftCount - 1] * static_cast<float>(leftCount) +
                               HalfArea(r0, r1) * static_cast<float>(end - i);
            if (cost < bestCost)
            {
                bestCost = cost;
                bestAxis = axis;
                bestSplit = i;
            }
        }
    }
    std::sort(items.begin() + begin, items.begin() + end,
              [bestAxis](const BvhItem& a, const BvhItem& b)
              { return Axis(a.centroid, bestAxis) < Axis(b.centroid, bestAxis); });

    const std::uint32_t left = static_cast<std::uint32_t>(nodes.size());
    nodes.push_back(GpuNode{});
    nodes.push_back(GpuNode{});
    node.leftFirst = left;
    node.count = 0;
    nodes[index] = node;
    BuildBvh(items, nodes, left, begin, bestSplit, firstSlot);
    BuildBvh(items, nodes, left + 1, bestSplit, end, firstSlot);
}

// Writes node `index` and its subtree in depth-first order. Each node's last
// field becomes (index of the first node after its subtree << 8) | object count.
void FlattenBvh(const std::vector<GpuNode>& tree, std::uint32_t index, std::vector<GpuNode>& out)
{
    const std::uint32_t self = static_cast<std::uint32_t>(out.size());
    const GpuNode node = tree[index];
    out.push_back(node);
    if (node.count == 0)
    {
        FlattenBvh(tree, node.leftFirst, out);
        FlattenBvh(tree, node.leftFirst + 1, out);
    }
    out[self].count = (static_cast<std::uint32_t>(out.size()) << 8) | (node.count & 0xFFu);
}

bool SameView(const ViewState& a, const ViewState& b) noexcept
{
    return Length(a.position - b.position) < 1.0e-6f && Dot(a.forward, b.forward) > 0.9999999f &&
           Dot(a.up, b.up) > 0.9999999f && a.tanHalfFovX == b.tanHalfFovX &&
           a.tanHalfFovY == b.tanHalfFovY;
}

// The overlay font: printable ASCII rasterised once by GDI (Consolas, with
// grey-scale anti-aliasing) into 8x16 cells, 4 bits of coverage per pixel.
std::vector<std::uint32_t> BuildFontAtlas()
{
    std::vector<std::uint32_t> atlas(static_cast<std::size_t>(kGlyphCount) * kGlyphHeight, 0u);
#if defined(_WIN32)
    const int width = static_cast<int>(kGlyphWidth * kGlyphCount);
    const int height = static_cast<int>(kGlyphHeight);
    HDC dc = CreateCompatibleDC(nullptr);
    if (dc == nullptr)
        return atlas;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HFONT font =
        CreateFontA(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, ANSI_CHARSET, OUT_TT_PRECIS,
                    CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas");
    if (bitmap != nullptr && bits != nullptr && font != nullptr)
    {
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
        HGDIOBJ oldFont = SelectObject(dc, font);
        std::memset(bits, 0, static_cast<std::size_t>(width) * height * 4);
        SetTextColor(dc, RGB(255, 255, 255));
        SetBkMode(dc, TRANSPARENT);
        TEXTMETRICA metrics{};
        GetTextMetricsA(dc, &metrics);
        const int top = (height - static_cast<int>(metrics.tmHeight)) / 2;
        for (std::uint32_t c = 0; c < kGlyphCount; ++c)
        {
            const char ch = static_cast<char>(32 + c);
            SIZE size{};
            GetTextExtentPoint32A(dc, &ch, 1, &size);
            const int x = static_cast<int>(c * kGlyphWidth) +
                          (static_cast<int>(kGlyphWidth) - static_cast<int>(size.cx)) / 2;
            TextOutA(dc, x, top, &ch, 1);
        }
        GdiFlush();
        const std::uint32_t* pixels = static_cast<const std::uint32_t*>(bits);
        for (std::uint32_t c = 0; c < kGlyphCount; ++c)
        {
            for (std::uint32_t y = 0; y < kGlyphHeight; ++y)
            {
                std::uint32_t row = 0;
                for (std::uint32_t x = 0; x < kGlyphWidth; ++x)
                {
                    const std::uint32_t p =
                        pixels[static_cast<std::size_t>(y) * width + c * kGlyphWidth + x];
                    const std::uint32_t r = (p >> 16) & 0xFFu;
                    const std::uint32_t g = (p >> 8) & 0xFFu;
                    const std::uint32_t b = p & 0xFFu;
                    const std::uint32_t a = std::max(r, std::max(g, b));
                    row |= ((a * 15u + 127u) / 255u) << (x * 4u);
                }
                atlas[static_cast<std::size_t>(c) * kGlyphHeight + y] = row;
            }
        }
        SelectObject(dc, oldFont);
        SelectObject(dc, oldBitmap);
    }
    if (font != nullptr)
        DeleteObject(font);
    if (bitmap != nullptr)
        DeleteObject(bitmap);
    DeleteDC(dc);
#endif
    return atlas;
}

// The material noise volume: smooth value noise on a lattice with period 16,
// sampled at 4 texels per cell (64^3, one byte each). The shaders read it with
// trilinear filtering; between the texels the curve is close to the
// smoothstep-interpolated noise it replaces.
constexpr std::uint32_t kNoiseSize = 64;
constexpr std::uint32_t kNoisePeriod = 16;
constexpr std::uint32_t kNoiseRowPitch = 256;  // D3D12 copy rows are 256-byte aligned

float LatticeValue(std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept
{
    std::uint32_t h = (x % kNoisePeriod) * 73856093u ^ (y % kNoisePeriod) * 19349663u ^
                      (z % kNoisePeriod) * 83492791u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return static_cast<float>(h & 0xFFFFu) / 65535.0f;
}

std::vector<std::uint8_t> BuildNoiseVolume()
{
    std::vector<std::uint8_t> bytes(
        static_cast<std::size_t>(kNoiseRowPitch) * kNoiseSize * kNoiseSize, 0);
    const float cellsPerTexel = static_cast<float>(kNoisePeriod) / static_cast<float>(kNoiseSize);
    auto smooth = [](float t) { return t * t * (3.0f - 2.0f * t); };
    for (std::uint32_t z = 0; z < kNoiseSize; ++z)
        for (std::uint32_t y = 0; y < kNoiseSize; ++y)
            for (std::uint32_t x = 0; x < kNoiseSize; ++x)
            {
                const float px = static_cast<float>(x) * cellsPerTexel;
                const float py = static_cast<float>(y) * cellsPerTexel;
                const float pz = static_cast<float>(z) * cellsPerTexel;
                const std::uint32_t ix = static_cast<std::uint32_t>(px);
                const std::uint32_t iy = static_cast<std::uint32_t>(py);
                const std::uint32_t iz = static_cast<std::uint32_t>(pz);
                const float fx = smooth(px - static_cast<float>(ix));
                const float fy = smooth(py - static_cast<float>(iy));
                const float fz = smooth(pz - static_cast<float>(iz));
                float c[2][2];
                for (std::uint32_t dz = 0; dz < 2; ++dz)
                    for (std::uint32_t dy = 0; dy < 2; ++dy)
                        c[dz][dy] = Lerp(LatticeValue(ix, iy + dy, iz + dz),
                                         LatticeValue(ix + 1, iy + dy, iz + dz), fx);
                const float v = Lerp(Lerp(c[0][0], c[0][1], fy), Lerp(c[1][0], c[1][1], fy), fz);
                bytes[(static_cast<std::size_t>(z) * kNoiseSize + y) * kNoiseRowPitch + x] =
                    static_cast<std::uint8_t>(std::min(255.0f, v * 255.0f + 0.5f));
            }
    return bytes;
}

// Real spherical-harmonic basis, bands 0-2. The same ordering and constants
// are used by AmbientIrradiance() in common.hlsl.
void ShBasis(Vec3 d, float out[9]) noexcept
{
    out[0] = 0.282095f;
    out[1] = 0.488603f * d.y;
    out[2] = 0.488603f * d.z;
    out[3] = 0.488603f * d.x;
    out[4] = 1.092548f * d.x * d.y;
    out[5] = 1.092548f * d.y * d.z;
    out[6] = 0.315392f * (3.0f * d.z * d.z - 1.0f);
    out[7] = 1.092548f * d.x * d.z;
    out[8] = 0.546274f * (d.x * d.x - d.y * d.y);
}

// Projects the environment's ambient light (the sky table above the horizon,
// a sunlit ground below it; the sun disc itself is left out because every
// shading point samples it with a shadow ray) onto SH and convolves it with
// the clamped cosine (Ramamoorthi & Hanrahan 2001). The shaders then get
// irradiance for any normal from nine coefficients: a noise-free ambient term.
void ProjectAmbient(const SkyResult& sky, Vec3 sunDir, float sunCosRadius, float out[9][4]) noexcept
{
    double c[9][3] = {};
    double upIrradiance[3] = {};
    const float dTheta = kPi / static_cast<float>(kSkyLutHeight);
    const float dPhi = 2.0f * kPi / static_cast<float>(kSkyLutWidth);
    // Pass 0 integrates the sky; pass 1 adds the ground, which needs the sky's
    // irradiance on a horizontal surface first.
    for (int pass = 0; pass < 2; ++pass)
    {
        Vec3 ground{};
        if (pass == 1)
        {
            const float sunSolidAngle = 2.0f * kPi * (1.0f - sunCosRadius);
            const float sunUp = std::max(sunDir.y, 0.0f);
            constexpr float kGroundAlbedo = 0.4f;
            for (int k = 0; k < 3; ++k)
            {
                const float sun = (k == 0   ? sky.sunRadiance.x
                                   : k == 1 ? sky.sunRadiance.y
                                            : sky.sunRadiance.z) *
                                  sunSolidAngle * sunUp;
                const float e = sun + static_cast<float>(upIrradiance[k]);
                (k == 0 ? ground.x : k == 1 ? ground.y : ground.z) = kGroundAlbedo * e / kPi;
            }
        }
        for (std::uint32_t y = 0; y < kSkyLutHeight; ++y)
        {
            const float theta = (static_cast<float>(y) + 0.5f) * dTheta;
            const float st = std::sin(theta);
            const float ct = std::cos(theta);
            const bool lower = ct < 0.0f;
            if ((pass == 0) == lower)
                continue;
            for (std::uint32_t x = 0; x < kSkyLutWidth; ++x)
            {
                const float phi =
                    ((static_cast<float>(x) + 0.5f) / static_cast<float>(kSkyLutWidth) - 0.5f) *
                    2.0f * kPi;
                const Vec3 d = V3(st * std::sin(phi), ct, -st * std::cos(phi));
                const float* t = &sky.texels[(static_cast<std::size_t>(y) * kSkyLutWidth + x) * 4];
                const float L[3] = {lower ? ground.x : t[0], lower ? ground.y : t[1],
                                    lower ? ground.z : t[2]};
                const float w = st * dTheta * dPhi;
                float basis[9];
                ShBasis(d, basis);
                for (int i = 0; i < 9; ++i)
                    for (int k = 0; k < 3; ++k)
                        c[i][k] += static_cast<double>(L[k] * basis[i] * w);
                if (!lower)
                    for (int k = 0; k < 3; ++k)
                        upIrradiance[k] += static_cast<double>(L[k] * ct * w);
            }
        }
    }
    const float band[9] = {kPi,        2.0f * kPi / 3.0f, 2.0f * kPi / 3.0f, 2.0f * kPi / 3.0f,
                           kPi / 4.0f, kPi / 4.0f,        kPi / 4.0f,        kPi / 4.0f,
                           kPi / 4.0f};
    for (int i = 0; i < 9; ++i)
    {
        for (int k = 0; k < 3; ++k)
            out[i][k] = static_cast<float>(c[i][k]) * band[i];
        out[i][3] = 0.0f;
    }
}

}  // namespace

// ---- Overlay text ----------------------------------------------------------

void OverlayText::Clear() noexcept
{
    std::memset(words, 0, sizeof(words));
    lines = 0;
    widest = 0;
}

void OverlayText::Add(std::uint32_t rgb, const char* text) noexcept
{
    if (lines >= kOverlayLines || text == nullptr)
        return;
    std::uint32_t* line = words + lines * kOverlayLineWords;
    std::uint32_t length = 0;
    while (text[length] != '\0' && length < kOverlayChars)
    {
        const std::uint32_t ch = static_cast<unsigned char>(text[length]);
        line[1 + length / 4] |= (ch < 32u || ch > 127u ? 32u : ch) << ((length & 3u) * 8u);
        ++length;
    }
    line[0] = (rgb & 0xFFFFFFu) | (length << 24);
    widest = std::max(widest, length);
    ++lines;
}

// ---- Renderer ----------------------------------------------------------------

LiveRenderer::~LiveRenderer()
{
    Destroy();
}

bool LiveRenderer::MakeBuffer(TrackedBuffer& out, std::uint64_t bytes, std::uint32_t stride,
                              BufferUsage usage, const char* label)
{
    cyber::rhi::BufferDesc desc{};
    desc.usage = usage;
    desc.sizeBytes = bytes;
    desc.elementStride = stride;
    desc.label = label;
    auto created = m_device->CreateBuffer(desc);
    if (!created)
    {
        Fail(label, created.Error());
        return false;
    }
    out.handle = created.Value();
    out.state = ResourceState::Undefined;
    return true;
}

bool LiveRenderer::MakeTexture(TrackedTexture& out, std::uint32_t width, std::uint32_t height,
                               const char* label, cyber::rhi::Format format)
{
    cyber::rhi::TextureDesc desc{};
    desc.dimension = cyber::rhi::TextureDimension::Dim2D;
    desc.format = format;
    desc.usage = cyber::rhi::TextureUsage::Sampled | cyber::rhi::TextureUsage::Storage;
    desc.width = width;
    desc.height = height;
    desc.label = label;
    auto created = m_device->CreateTexture(desc);
    if (!created)
    {
        Fail(label, created.Error());
        return false;
    }
    out.handle = created.Value();
    cyber::rhi::TextureViewDesc viewDesc{};
    viewDesc.texture = out.handle;
    viewDesc.format = format;
    viewDesc.dimension = cyber::rhi::TextureDimension::Dim2D;
    viewDesc.range.mipLevelCount = 1;
    viewDesc.range.layerCount = 1;
    viewDesc.label = label;
    auto view = m_device->CreateTextureView(viewDesc);
    if (!view)
    {
        Fail(label, view.Error());
        return false;
    }
    out.view = view.Value();
    out.state = ResourceState::Undefined;
    return true;
}

bool LiveRenderer::CreateComputePass(Pass& pass, const unsigned char* code, std::size_t size,
                                     const BindGroupLayoutEntry* entries, std::uint32_t count,
                                     bool pushConstants, const char* label)
{
    cyber::rhi::ShaderDesc shaderDesc{};
    shaderDesc.stage = ShaderStage::Compute;
    shaderDesc.format = cyber::rhi::ShaderBytecodeFormat::Dxil;
    shaderDesc.code = Bytes(code, size);
    shaderDesc.entryPoint = "main";
    shaderDesc.label = label;
    auto shader = m_device->CreateShader(shaderDesc);
    if (!shader)
    {
        Fail(label, shader.Error());
        return false;
    }
    pass.shader = shader.Value();

    cyber::rhi::BindGroupLayoutDesc layoutDesc{};
    layoutDesc.entries = Span<const BindGroupLayoutEntry>(entries, count);
    layoutDesc.label = label;
    auto layout = m_device->CreateBindGroupLayout(layoutDesc);
    if (!layout)
    {
        Fail(label, layout.Error());
        return false;
    }
    pass.groupLayout = layout.Value();

    cyber::rhi::PushConstantRange range{};
    range.offsetBytes = 0;
    range.sizeBytes = 16;
    range.stages = cyber::rhi::ShaderStageBit(ShaderStage::Compute);
    cyber::rhi::PipelineLayoutDesc pipelineLayoutDesc{};
    pipelineLayoutDesc.groups[static_cast<std::uint32_t>(cyber::rhi::BindGroupSlot::PerFrame)] =
        pass.groupLayout;
    if (pushConstants)
        pipelineLayoutDesc.pushConstants = Span<const cyber::rhi::PushConstantRange>(&range, 1);
    pipelineLayoutDesc.label = label;
    auto pipelineLayout = m_device->CreatePipelineLayout(pipelineLayoutDesc);
    if (!pipelineLayout)
    {
        Fail(label, pipelineLayout.Error());
        return false;
    }
    pass.pipelineLayout = pipelineLayout.Value();

    cyber::rhi::ComputePipelineDesc pipelineDesc{};
    pipelineDesc.layout = pass.pipelineLayout;
    pipelineDesc.computeShader = pass.shader;
    pipelineDesc.cache = m_pipelineCache;
    pipelineDesc.label = label;
    auto pipeline = m_device->CreateComputePipeline(pipelineDesc);
    if (!pipeline)
    {
        Fail(label, pipeline.Error());
        return false;
    }
    pass.pipeline = pipeline.Value();
    return true;
}

bool LiveRenderer::CreatePipelines()
{
    using namespace cyber::photon::shaders;
    if (!CreateComputePass(m_probeTrace, kProbeTrace, sizeof(kProbeTrace), kProbeTraceLayout,
                           CountOf(kProbeTraceLayout), true, "photon probe rays") ||
        !CreateComputePass(m_probeBlend[0], kProbeBlendIrradiance, sizeof(kProbeBlendIrradiance),
                           kProbeBlendIrradianceLayout, CountOf(kProbeBlendIrradianceLayout), true,
                           "photon probe irradiance") ||
        !CreateComputePass(m_probeBlend[1], kProbeBlendDistance, sizeof(kProbeBlendDistance),
                           kProbeBlendDistanceLayout, CountOf(kProbeBlendDistanceLayout), true,
                           "photon probe distance") ||
        !CreateComputePass(m_gbuffer, kGbuffer, sizeof(kGbuffer), kGbufferLayout,
                           CountOf(kGbufferLayout), false, "photon visibility") ||
        !CreateComputePass(m_lightVis, kLightVis, sizeof(kLightVis), kLightVisLayout,
                           CountOf(kLightVisLayout), false, "photon sun and occlusion") ||
        !CreateComputePass(m_reflect, kReflect, sizeof(kReflect), kTracedLayout,
                           CountOf(kTracedLayout), false, "photon reflections") ||
        !CreateComputePass(m_glossy, kGlossy, sizeof(kGlossy), kTracedLayout,
                           CountOf(kTracedLayout), false, "photon glossy") ||
        !CreateComputePass(m_glossyFilter, kGlossyFilter, sizeof(kGlossyFilter),
                           kGlossyFilterLayout, CountOf(kGlossyFilterLayout), true,
                           "photon glossy filter") ||
        !CreateComputePass(m_shade, kShade, sizeof(kShade), kShadeLayout, CountOf(kShadeLayout),
                           false, "photon shade") ||
        !CreateComputePass(m_edgeArgs, kEdgeArgs, sizeof(kEdgeArgs), kEdgeArgsLayout,
                           CountOf(kEdgeArgsLayout), true, "photon edge list") ||
        !CreateComputePass(m_edgeAa, kEdgeAa, sizeof(kEdgeAa), kEdgeAaLayout,
                           CountOf(kEdgeAaLayout), false, "photon edge anti-aliasing") ||
        !CreateComputePass(m_edgeResolve, kEdgeResolve, sizeof(kEdgeResolve), kEdgeResolveLayout,
                           CountOf(kEdgeResolveLayout), false, "photon edge resolve") ||
        !CreateComputePass(m_selectionPass, kSelection, sizeof(kSelection), kSelectionLayout,
                           CountOf(kSelectionLayout), false, "photon selection mask") ||
        !CreateComputePass(m_linesClear, kLinesClear, sizeof(kLinesClear), kLinesClearLayout,
                           CountOf(kLinesClearLayout), false, "photon debug lines clear") ||
        !CreateComputePass(m_linesDraw, kLinesDraw, sizeof(kLinesDraw), kLinesDrawLayout,
                           CountOf(kLinesDrawLayout), false, "photon debug lines") ||
        !CreateComputePass(m_tsr, kTsr, sizeof(kTsr), kTsrLayout, CountOf(kTsrLayout), false,
                           "photon temporal super resolution"))
        return false;

    const unsigned char* bloomCode[4] = {kBloomDown, kBloomExposure, kBloomBlurH, kBloomBlurV};
    const std::size_t bloomSize[4] = {sizeof(kBloomDown), sizeof(kBloomExposure),
                                      sizeof(kBloomBlurH), sizeof(kBloomBlurV)};
    for (std::uint32_t i = 0; i < 4; ++i)
    {
        if (!CreateComputePass(m_bloom[i], bloomCode[i], bloomSize[i], kBloomLayout,
                               CountOf(kBloomLayout), false, "photon bloom"))
            return false;
    }

    cyber::rhi::SamplerDesc samplerDesc{};
    samplerDesc.minFilter = cyber::rhi::FilterMode::Linear;
    samplerDesc.magFilter = cyber::rhi::FilterMode::Linear;
    samplerDesc.mipmapFilter = cyber::rhi::FilterMode::Linear;
    samplerDesc.addressU = cyber::rhi::AddressMode::ClampToEdge;
    samplerDesc.addressV = cyber::rhi::AddressMode::ClampToEdge;
    samplerDesc.addressW = cyber::rhi::AddressMode::ClampToEdge;
    samplerDesc.label = "photon linear clamp";
    auto sampler = m_device->CreateSampler(samplerDesc);
    if (!sampler)
    {
        Fail("CreateSampler", sampler.Error());
        return false;
    }
    m_linearClamp = sampler.Value();
    samplerDesc.addressU = cyber::rhi::AddressMode::Repeat;
    samplerDesc.addressV = cyber::rhi::AddressMode::Repeat;
    samplerDesc.addressW = cyber::rhi::AddressMode::Repeat;
    samplerDesc.label = "photon linear wrap";
    auto wrapSampler = m_device->CreateSampler(samplerDesc);
    if (!wrapSampler)
    {
        Fail("CreateSampler", wrapSampler.Error());
        return false;
    }
    m_linearWrap = wrapSampler.Value();

    // Present: a full-screen triangle through the graphics pipeline.
    cyber::rhi::ShaderDesc vsDesc{};
    vsDesc.stage = ShaderStage::Vertex;
    vsDesc.format = cyber::rhi::ShaderBytecodeFormat::Dxil;
    vsDesc.code = Bytes(kPresentVs, sizeof(kPresentVs));
    vsDesc.entryPoint = "main";
    vsDesc.label = "photon present vs";
    auto vs = m_device->CreateShader(vsDesc);
    cyber::rhi::ShaderDesc psDesc = vsDesc;
    psDesc.stage = ShaderStage::Pixel;
    psDesc.code = Bytes(kPresentPs, sizeof(kPresentPs));
    psDesc.label = "photon present ps";
    auto ps = m_device->CreateShader(psDesc);
    if (!vs || !ps)
    {
        Fail("present shaders", !vs ? vs.Error() : ps.Error());
        return false;
    }
    m_presentVs = vs.Value();
    m_presentPs = ps.Value();

    cyber::rhi::BindGroupLayoutDesc layoutDesc{};
    layoutDesc.entries = Span<const BindGroupLayoutEntry>(kPresentLayout, CountOf(kPresentLayout));
    auto layout = m_device->CreateBindGroupLayout(layoutDesc);
    if (!layout)
    {
        Fail("present layout", layout.Error());
        return false;
    }
    m_presentGroupLayout = layout.Value();
    cyber::rhi::PipelineLayoutDesc pipelineLayoutDesc{};
    pipelineLayoutDesc.groups[static_cast<std::uint32_t>(cyber::rhi::BindGroupSlot::PerFrame)] =
        m_presentGroupLayout;
    auto pipelineLayout = m_device->CreatePipelineLayout(pipelineLayoutDesc);
    if (!pipelineLayout)
    {
        Fail("present pipeline layout", pipelineLayout.Error());
        return false;
    }
    m_presentPipelineLayout = pipelineLayout.Value();

    const cyber::rhi::VertexBinding binding{8, cyber::rhi::VertexInputRate::PerVertex};
    const cyber::rhi::VertexAttribute attribute{0, 0, cyber::rhi::Format::RG32Float, 0};
    cyber::rhi::ColorAttachmentState color{};
    color.format = cyber::rhi::Format::BGRA8Unorm;
    cyber::rhi::GraphicsPipelineDesc pipelineDesc{};
    pipelineDesc.layout = m_presentPipelineLayout;
    pipelineDesc.vertexShader = m_presentVs;
    pipelineDesc.pixelShader = m_presentPs;
    pipelineDesc.cache = m_pipelineCache;
    pipelineDesc.vertexLayout.bindings = Span<const cyber::rhi::VertexBinding>(&binding, 1);
    pipelineDesc.vertexLayout.attributes = Span<const cyber::rhi::VertexAttribute>(&attribute, 1);
    pipelineDesc.rasterizer.cullMode = cyber::rhi::CullMode::None;
    pipelineDesc.depthStencil.depthTestEnabled = false;
    pipelineDesc.depthStencil.depthWriteEnabled = false;
    pipelineDesc.colorAttachments = Span<const cyber::rhi::ColorAttachmentState>(&color, 1);
    pipelineDesc.label = "photon present";
    auto pipeline = m_device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        Fail("present pipeline", pipeline.Error());
        return false;
    }
    m_presentPipeline = pipeline.Value();
    return true;
}

// Uploads what never changes: the full-screen triangle and the overlay font.
bool LiveRenderer::UploadStatic()
{
    const float triangle[6] = {-1.0f, -1.0f, -1.0f, 3.0f, 3.0f, -1.0f};
    const std::vector<std::uint32_t> font = BuildFontAtlas();
    const std::vector<std::uint8_t> noise = BuildNoiseVolume();
    TrackedBuffer vertices{};
    TrackedBuffer upload{};
    const std::uint64_t noiseOffset =
        ((256 + kFontBytes + 511) / 512) * 512;  // copies need 512-byte alignment
    const std::uint64_t uploadBytes = noiseOffset + noise.size();

    cyber::rhi::TextureDesc noiseDesc{};
    noiseDesc.dimension = cyber::rhi::TextureDimension::Dim3D;
    noiseDesc.format = cyber::rhi::Format::R8Unorm;
    noiseDesc.usage = cyber::rhi::TextureUsage::Sampled | cyber::rhi::TextureUsage::CopyDestination;
    noiseDesc.width = kNoiseSize;
    noiseDesc.height = kNoiseSize;
    noiseDesc.depth = kNoiseSize;
    noiseDesc.label = "photon noise volume";
    auto noiseTexture = m_device->CreateTexture(noiseDesc);
    if (!noiseTexture)
    {
        Fail("noise volume", noiseTexture.Error());
        return false;
    }
    m_noise.handle = noiseTexture.Value();
    cyber::rhi::TextureViewDesc noiseView{};
    noiseView.texture = m_noise.handle;
    noiseView.format = cyber::rhi::Format::R8Unorm;
    noiseView.dimension = cyber::rhi::TextureDimension::Dim3D;
    noiseView.range.mipLevelCount = 1;
    noiseView.range.layerCount = 1;
    noiseView.label = "photon noise volume";
    auto noiseViewHandle = m_device->CreateTextureView(noiseView);
    if (!noiseViewHandle)
    {
        Fail("noise volume view", noiseViewHandle.Error());
        return false;
    }
    m_noise.view = noiseViewHandle.Value();
    if (!MakeBuffer(vertices, sizeof(triangle), 0,
                    BufferUsage::Vertex | BufferUsage::CopyDestination, "photon triangle") ||
        !MakeBuffer(upload, uploadBytes, 0, BufferUsage::HostVisible | BufferUsage::CopySource,
                    "photon static upload"))
        return false;
    m_fullscreenTriangle = vertices.handle;
    if (!m_device->WriteBuffer(upload.handle, 0, Bytes(triangle, sizeof(triangle))) ||
        !m_device->WriteBuffer(upload.handle, 256, Bytes(font.data(), kFontBytes)) ||
        !m_device->WriteBuffer(upload.handle, noiseOffset, Bytes(noise.data(), noise.size())))
    {
        std::fprintf(stderr, "photon: static upload write failed\n");
        return false;
    }
    cyber::rhi::CommandListDesc listDesc{};
    listDesc.label = "photon setup";
    auto created = m_device->CreateCommandList(listDesc);
    if (!created)
    {
        Fail("CreateCommandList", created.Error());
        return false;
    }
    cyber::rhi::CommandList list = std::move(created.Value());
    if (auto begun = list.Begin(); !begun)
    {
        Fail("setup Begin", begun.Error());
        return false;
    }
    bool ok = Transition(list, upload, ResourceState::CopySource) &&
              Transition(list, vertices, ResourceState::CopyDestination) &&
              Transition(list, m_font, ResourceState::CopyDestination) &&
              Transition(list, m_noise, ResourceState::CopyDestination);
    ok = ok && static_cast<bool>(list.CopyBuffer(
                   cyber::rhi::BufferCopy{upload.handle, 0, vertices.handle, 0, sizeof(triangle)}));
    ok = ok && static_cast<bool>(list.CopyBuffer(
                   cyber::rhi::BufferCopy{upload.handle, 256, m_font.handle, 0, kFontBytes}));
    cyber::rhi::BufferTextureCopy noiseCopy{};
    noiseCopy.buffer = upload.handle;
    noiseCopy.bufferOffset = noiseOffset;
    noiseCopy.bufferRowPitch = kNoiseRowPitch;
    noiseCopy.bufferDepthPitch = kNoiseRowPitch * kNoiseSize;
    noiseCopy.texture = m_noise.handle;
    noiseCopy.width = kNoiseSize;
    noiseCopy.height = kNoiseSize;
    noiseCopy.depth = kNoiseSize;
    ok = ok && static_cast<bool>(list.CopyBufferToTexture(noiseCopy));
    ok = ok && Transition(list, vertices, ResourceState::VertexBuffer) &&
         Transition(list, m_font, ResourceState::ShaderRead) &&
         Transition(list, m_noise, ResourceState::ShaderRead);
    if (!ok || !list.End())
    {
        std::fprintf(stderr, "photon: setup recording failed\n");
        return false;
    }
    const cyber::rhi::CommandListHandle handle = list.Handle();
    cyber::rhi::SubmitDesc submit{};
    submit.queue = cyber::rhi::QueueKind::Graphics;
    submit.commandLists = Span<const cyber::rhi::CommandListHandle>(&handle, 1);
    if (!m_device->Submit(submit) || !m_device->WaitIdle())
    {
        std::fprintf(stderr, "photon: setup upload failed\n");
        return false;
    }
    (void)m_device->DestroyBuffer(upload.handle);
    return true;
}

void LiveRenderer::OpenPipelineCache(const char* path)
{
    cyber::memory::HeapAllocator heap;
    cyber::rhi::PipelineCacheDesc desc{};
    desc.label = "photon pipelines";
    if (path != nullptr && cyber::platform::Exists(path))
    {
        auto bytes = cyber::platform::ReadFile(path, heap);
        if (bytes)
        {
            desc.initialData = cyber::memory::Span<const cyber::memory::Byte>(bytes.Value().Data(),
                                                                              bytes.Value().Size());
            auto cache = m_device->CreatePipelineCache(desc);
            if (cache)
            {
                m_pipelineCache = cache.Value();
                return;
            }
        }
        desc.initialData = {};
    }
    auto cache = m_device->CreatePipelineCache(desc);
    if (cache)
        m_pipelineCache = cache.Value();
}

void LiveRenderer::SavePipelineCache(const char* path)
{
    if (path == nullptr || !m_pipelineCache.IsValid())
        return;
    cyber::memory::HeapAllocator heap;
    auto bytes = m_device->PipelineCacheBytes(m_pipelineCache, heap);
    if (bytes && bytes.Value().Size() > 0)
    {
        // Persisting is best effort: a read-only location only costs speed.
        (void)cyber::platform::WriteFile(path, cyber::memory::Span<const cyber::memory::Byte>(
                                                   bytes.Value().Data(), bytes.Value().Size()));
    }
}

namespace
{

// The largest render scale a screen of `pixels` may use: the quality's
// maximum, limited to kMaxRenderPixels.
float CappedScreenScale(float scale, double pixels) noexcept
{
    if (pixels > 0.0 && pixels * scale * scale > kMaxRenderPixels)
        scale = static_cast<float>(std::sqrt(kMaxRenderPixels / pixels));
    return Clamp(scale, 0.5f, 2.0f);
}

QualitySettings Sanitize(QualitySettings q) noexcept
{
    q.edgeSamples = q.edgeSamples >= 16 ? 16u : (q.edgeSamples >= 8 ? 8u : 4u);
    q.maxScreenScale = std::isfinite(q.maxScreenScale) ? Clamp(q.maxScreenScale, 0.5f, 2.0f) : 1.0f;
    q.probeSpacing = std::isfinite(q.probeSpacing) ? Clamp(q.probeSpacing, 0.25f, 16.0f) : 1.0f;
    q.probeRays = std::min(std::max(q.probeRays, 16u), 256u);
    q.probeRaysPerFrame = std::min(std::max(q.probeRaysPerFrame, q.probeRays), 1u << 21);
    q.materialFootprint =
        std::isfinite(q.materialFootprint) ? Clamp(q.materialFootprint, 0.5f, 4.0f) : 1.5f;
    return q;
}

}  // namespace

bool LiveRenderer::Create(cyber::rhi::Device& device, std::uint32_t width, std::uint32_t height,
                          float maxScale, float screenScale, const char* pipelineCachePath)
{
    m_device = &device;
    m_screenWidth = width;
    m_screenHeight = height;
    m_quality = Sanitize(m_quality);
    m_allocatedScreenScale = m_quality.maxScreenScale;
    m_maxScale = Clamp(maxScale, 0.25f, 1.0f);
    m_screenScale = Clamp(screenScale, kMinScreenScale, 2.0f);
    UpdateSizes(m_screenScale, std::min(0.5f, m_maxScale));
    // GPU pass timings: optional, the renderer works without them (hosts then
    // fall back to CPU frame times).
    {
        const std::uint64_t frequency =
            m_device->TimestampFrequency(cyber::rhi::QueueKind::Graphics);
        cyber::rhi::TimestampQueryHeapDesc queryDesc{};
        queryDesc.queryCount = kQueriesPerSlot * kFramesInFlight;
        queryDesc.label = "photon pass timings";
        if (frequency != 0)
        {
            auto heap = m_device->CreateTimestampQueryHeap(queryDesc);
            if (heap)
            {
                m_timestamps = heap.Value();
                m_timestampPeriodMs = 1000.0 / static_cast<double>(frequency);
            }
        }
    }
    if (pipelineCachePath != nullptr)
        OpenPipelineCache(pipelineCachePath);
    if (!CreatePipelines())
        return false;
    SavePipelineCache(pipelineCachePath);

    const BufferUsage staged = BufferUsage::Storage | BufferUsage::CopyDestination;
    if (!MakeBuffer(m_staging[0], kStagingBytes, 0,
                    BufferUsage::HostVisible | BufferUsage::CopySource, "photon staging 0") ||
        !MakeBuffer(m_staging[1], kStagingBytes, 0,
                    BufferUsage::HostVisible | BufferUsage::CopySource, "photon staging 1") ||
        !MakeBuffer(m_constants, kConstantBytes, 0,
                    BufferUsage::Uniform | BufferUsage::CopyDestination, "photon constants") ||
        !MakeBuffer(m_objects, sizeof(GpuObject) * kMaxObjects, sizeof(GpuObject), staged,
                    "photon objects") ||
        !MakeBuffer(m_lights, sizeof(GpuLight) * kMaxLights, sizeof(GpuLight), staged,
                    "photon lights") ||
        !MakeBuffer(m_sky, kSkyBytes, 16, staged, "photon sky") ||
        !MakeBuffer(m_exposure, 16, 16, BufferUsage::Storage, "photon exposure") ||
        !MakeBuffer(m_nodes, sizeof(GpuNode) * kMaxNodes, sizeof(GpuNode), staged, "photon bvh") ||
        !MakeBuffer(m_overlay, kOverlayBytes, 4, staged, "photon overlay text") ||
        !MakeBuffer(m_font, kFontBytes, 4, staged, "photon overlay font") ||
        !MakeBuffer(m_debugLines, sizeof(GpuLine) * kMaxDebugLines, sizeof(GpuLine), staged,
                    "photon debug lines"))
        return false;
    if (!UploadStatic())
        return false;
    return CreateProbeResources() && CreateRenderResources() && CreateGlossyResources() &&
           CreateBindGroups();
}

std::uint32_t LiveRenderer::MaxRenderWidth() const noexcept
{
    const float scale =
        CappedScreenScale(m_allocatedScreenScale,
                          static_cast<double>(m_screenWidth) * static_cast<double>(m_screenHeight));
    return std::max(
        16u, static_cast<std::uint32_t>(std::round(static_cast<float>(m_screenWidth) * scale)));
}

std::uint32_t LiveRenderer::MaxRenderHeight() const noexcept
{
    const float scale =
        CappedScreenScale(m_allocatedScreenScale,
                          static_cast<double>(m_screenWidth) * static_cast<double>(m_screenHeight));
    return std::max(
        16u, static_cast<std::uint32_t>(std::round(static_cast<float>(m_screenHeight) * scale)));
}

std::uint32_t LiveRenderer::EdgeCapacity() const noexcept
{
    const std::uint64_t pixels = std::uint64_t{MaxRenderWidth()} * MaxRenderHeight();
    return static_cast<std::uint32_t>(std::max<std::uint64_t>(pixels / kEdgeShare, 64));
}

std::uint32_t LiveRenderer::ProbeRayCapacity() const noexcept
{
    return std::max(m_quality.probeRaysPerFrame, m_quality.probeRays * 8u);
}

void LiveRenderer::UpdateSizes(float screenScale, float glossyScale) noexcept
{
    const std::uint32_t maxWidth = MaxRenderWidth();
    const std::uint32_t maxHeight = MaxRenderHeight();
    const float maxScreen =
        CappedScreenScale(m_allocatedScreenScale,
                          static_cast<double>(m_screenWidth) * static_cast<double>(m_screenHeight));
    const float scale =
        Clamp(std::isfinite(screenScale) ? screenScale : 1.0f, kMinScreenScale, maxScreen);
    m_outWidth = std::min(maxWidth, std::max(16u, static_cast<std::uint32_t>(std::round(
                                                      static_cast<float>(m_screenWidth) * scale))));
    m_outHeight =
        std::min(maxHeight, std::max(16u, static_cast<std::uint32_t>(std::round(
                                              static_cast<float>(m_screenHeight) * scale))));
    m_scale = Clamp(std::isfinite(glossyScale) ? glossyScale : 0.5f, 0.25f, m_maxScale);
    const std::uint32_t glossyMaxWidth = std::max(
        8u, static_cast<std::uint32_t>(std::round(static_cast<float>(maxWidth) * m_maxScale)));
    const std::uint32_t glossyMaxHeight = std::max(
        8u, static_cast<std::uint32_t>(std::round(static_cast<float>(maxHeight) * m_maxScale)));
    m_width = std::min(glossyMaxWidth,
                       std::max(8u, static_cast<std::uint32_t>(
                                        std::round(static_cast<float>(m_outWidth) * m_scale))));
    m_height = std::min(glossyMaxHeight,
                        std::max(8u, static_cast<std::uint32_t>(
                                         std::round(static_cast<float>(m_outHeight) * m_scale))));
}

bool LiveRenderer::CreateRenderResources()
{
    // Render-resolution resources are allocated for the largest render scale:
    // every pass indexes them with the current frame's render width, so a
    // smaller scale uses the front of each buffer and the top-left of each
    // texture (dynamic resolution without reallocation).
    const std::uint32_t width = MaxRenderWidth();
    const std::uint32_t height = MaxRenderHeight();
    const std::uint64_t pixels = std::uint64_t{width} * height;
    const std::uint32_t bw = (width + 7) / 8;
    const std::uint32_t bh = (height + 7) / 8;
    const std::uint64_t bloomTexels = std::uint64_t{bw} * bh;
    const std::uint64_t edges = EdgeCapacity();
    const BufferUsage rw = BufferUsage::Storage;
    return MakeBuffer(m_gNative, pixels * 12, 12, rw, "photon gbuffer") &&
           MakeBuffer(m_lightVisibility, pixels * 8, 8, rw, "photon sun and occlusion") &&
           MakeBuffer(m_refl, pixels * 12, 12, rw, "photon reflections") &&
           MakeTexture(m_hdr, width, height, "photon hdr") &&
           MakeBuffer(m_edgeList, edges * 4, 4, rw, "photon edge list") &&
           MakeBuffer(m_edgeOut, edges * 16, 16, rw, "photon edge colours") &&
           MakeBuffer(m_edgeCounter, 16, 4, rw, "photon edge count") &&
           MakeBuffer(m_edgeArgsBuffer, 16, 4, rw | BufferUsage::Indirect,
                      "photon edge dispatch") &&
           MakeBuffer(m_selection, std::uint64_t{m_screenWidth} * m_screenHeight * 4, 4, rw,
                      "photon selection mask") &&
           MakeBuffer(m_lineTarget, std::uint64_t{m_screenWidth} * m_screenHeight * 4, 4, rw,
                      "photon debug line target") &&
           MakeBuffer(m_bloomA, bloomTexels * 16, 16, rw, "photon bloom a") &&
           MakeBuffer(m_bloomB, bloomTexels * 16, 16, rw, "photon bloom b") &&
           MakeTexture(m_bloomTex, bw, bh, "photon bloom") &&
           // The temporal history is at the screen resolution, whatever the
           // render resolution (that is what it upscales to).
           MakeTexture(m_history[0], m_screenWidth, m_screenHeight, "photon history a") &&
           MakeTexture(m_history[1], m_screenWidth, m_screenHeight, "photon history b") &&
           (m_historyValid = false, true);
}

bool LiveRenderer::CreateGlossyResources()
{
    const auto w = static_cast<std::uint64_t>(
        std::max(8.0f, std::round(static_cast<float>(MaxRenderWidth()) * m_maxScale)));
    const auto h = static_cast<std::uint64_t>(
        std::max(8.0f, std::round(static_cast<float>(MaxRenderHeight()) * m_maxScale)));
    return MakeBuffer(m_glossyBuffers[0], w * h * 8, 8, BufferUsage::Storage, "photon glossy a") &&
           MakeBuffer(m_glossyBuffers[1], w * h * 8, 8, BufferUsage::Storage, "photon glossy b");
}

bool LiveRenderer::CreateProbeResources()
{
    const std::uint32_t rows = (kMaxProbes + kProbesPerRow - 1) / kProbesPerRow;
    m_allocatedProbeRays = ProbeRayCapacity();
    const BufferUsage rw = BufferUsage::Storage;
    return MakeTexture(m_probeIrradiance, kProbesPerRow * kProbeIrradianceTexels,
                       rows * kProbeIrradianceTexels, "photon probe irradiance",
                       cyber::rhi::Format::RGBA16Float) &&
           MakeTexture(m_probeDistance, kProbesPerRow * kProbeDistanceTexels,
                       rows * kProbeDistanceTexels, "photon probe distance",
                       cyber::rhi::Format::RG16Float) &&
           MakeBuffer(m_probeStates, std::uint64_t{kMaxProbes} * 4, 4, rw, "photon probe states") &&
           MakeBuffer(m_probeIrradianceHistory,
                      std::uint64_t{kMaxProbes} * kProbeIrradianceInterior *
                          kProbeIrradianceInterior * 16,
                      16, rw, "photon probe irradiance history") &&
           MakeBuffer(m_probeDistanceHistory,
                      std::uint64_t{kMaxProbes} * kProbeDistanceInterior * kProbeDistanceInterior *
                          8,
                      8, rw, "photon probe distance history") &&
           MakeBuffer(m_probeRays, std::uint64_t{m_allocatedProbeRays} * 16, 16, rw,
                      "photon probe rays");
}

bool LiveRenderer::MakeGroup(cyber::rhi::BindGroupHandle& out,
                             cyber::rhi::BindGroupLayoutHandle layout,
                             const BindGroupLayoutEntry* entries, std::initializer_list<Bind> binds)
{
    cyber::rhi::BindingResource resources[24]{};
    std::uint32_t count = 0;
    for (const Bind& bind : binds)
    {
        cyber::rhi::BindingResource& resource = resources[count];
        resource.type = entries[count].type;
        if (bind.buffer != nullptr)
        {
            resource.buffer = bind.buffer->handle;
            resource.offset = 0;
            resource.size = m_device->BufferInfoOf(bind.buffer->handle).sizeBytes;
        }
        else if (bind.texture != nullptr)
        {
            resource.textureView = bind.texture->view;
        }
        else if (bind.sampler)
        {
            resource.sampler = bind.wrap ? m_linearWrap : m_linearClamp;
        }
        ++count;
    }
    cyber::rhi::BindGroupDesc desc{};
    desc.layout = layout;
    desc.resources = Span<const cyber::rhi::BindingResource>(resources, count);
    auto created = m_device->CreateBindGroup(desc);
    if (!created)
    {
        Fail("CreateBindGroup", created.Error());
        return false;
    }
    out = created.Value();
    return true;
}

bool LiveRenderer::CreateBindGroups()
{
    auto B = [](TrackedBuffer& buffer)
    {
        Bind bind;
        bind.buffer = &buffer;
        return bind;
    };
    auto Tx = [](TrackedTexture& texture)
    {
        Bind bind;
        bind.texture = &texture;
        return bind;
    };
    Bind clamp;
    clamp.sampler = true;
    Bind wrap;
    wrap.sampler = true;
    wrap.wrap = true;

    if (!MakeGroup(m_probeTraceGroup, m_probeTrace.groupLayout, kProbeTraceLayout,
                   {B(m_constants), B(m_objects), B(m_lights), B(m_sky), B(m_nodes), Tx(m_noise),
                    wrap, Tx(m_probeIrradiance), Tx(m_probeDistance), B(m_probeStates), clamp,
                    B(m_probeRays)}) ||
        !MakeGroup(m_probeBlendGroups[0], m_probeBlend[0].groupLayout, kProbeBlendIrradianceLayout,
                   {B(m_constants), B(m_probeRays), Tx(m_probeIrradiance), B(m_probeStates),
                    B(m_probeIrradianceHistory)}) ||
        !MakeGroup(m_probeBlendGroups[1], m_probeBlend[1].groupLayout, kProbeBlendDistanceLayout,
                   {B(m_constants), B(m_probeRays), Tx(m_probeDistance), B(m_probeStates),
                    B(m_probeDistanceHistory)}) ||
        !MakeGroup(m_gbufferGroup, m_gbuffer.groupLayout, kGbufferLayout,
                   {B(m_constants), B(m_objects), B(m_sky), Tx(m_noise), wrap, B(m_gNative)}) ||
        !MakeGroup(m_lightVisGroup, m_lightVis.groupLayout, kLightVisLayout,
                   {B(m_constants), B(m_objects), B(m_gNative), B(m_lightVisibility)}) ||
        !MakeGroup(m_reflectGroup, m_reflect.groupLayout, kTracedLayout,
                   {B(m_constants), B(m_objects), B(m_lights), B(m_sky), B(m_nodes), B(m_gNative),
                    Tx(m_noise), wrap, Tx(m_probeIrradiance), Tx(m_probeDistance), B(m_probeStates),
                    clamp, B(m_refl)}) ||
        !MakeGroup(m_glossyGroup, m_glossy.groupLayout, kTracedLayout,
                   {B(m_constants), B(m_objects), B(m_lights), B(m_sky), B(m_nodes), B(m_gNative),
                    Tx(m_noise), wrap, Tx(m_probeIrradiance), Tx(m_probeDistance), B(m_probeStates),
                    clamp, B(m_glossyBuffers[0])}))
        return false;
    for (std::uint32_t i = 0; i < 2; ++i)
    {
        // Filter pass i reads buffer i & 1 and writes the other one.
        if (!MakeGroup(
                m_glossyFilterGroups[i], m_glossyFilter.groupLayout, kGlossyFilterLayout,
                {B(m_constants), B(m_gNative), B(m_glossyBuffers[i]), B(m_glossyBuffers[1 - i])}) ||
            !MakeGroup(m_shadeGroups[i], m_shade.groupLayout, kShadeLayout,
                       {B(m_constants), B(m_objects), B(m_lights), B(m_sky), B(m_nodes),
                        B(m_gNative), B(m_lightVisibility), B(m_refl), B(m_glossyBuffers[i]),
                        Tx(m_probeIrradiance), Tx(m_probeDistance), B(m_probeStates), clamp,
                        Tx(m_hdr), B(m_edgeList), B(m_edgeCounter)}))
            return false;
    }
    if (!MakeGroup(m_edgeArgsGroup, m_edgeArgs.groupLayout, kEdgeArgsLayout,
                   {B(m_constants), B(m_edgeCounter), B(m_edgeArgsBuffer)}) ||
        !MakeGroup(m_edgeAaGroup, m_edgeAa.groupLayout, kEdgeAaLayout,
                   {B(m_constants), B(m_objects), B(m_lights), B(m_sky), B(m_nodes), B(m_gNative),
                    B(m_edgeList), Tx(m_hdr), B(m_exposure), Tx(m_noise), wrap,
                    Tx(m_probeIrradiance), Tx(m_probeDistance), B(m_probeStates), clamp,
                    B(m_edgeCounter), B(m_edgeOut), B(m_refl)}) ||
        !MakeGroup(m_edgeResolveGroup, m_edgeResolve.groupLayout, kEdgeResolveLayout,
                   {B(m_constants), B(m_edgeOut), B(m_edgeCounter), Tx(m_hdr)}) ||
        !MakeGroup(m_bloomDownGroup, m_bloom[0].groupLayout, kBloomLayout,
                   {B(m_constants), Tx(m_hdr), B(m_bloomB), clamp, B(m_bloomA), B(m_exposure),
                    Tx(m_bloomTex)}) ||
        !MakeGroup(m_presentGroup, m_presentGroupLayout, kPresentLayout,
                   {B(m_constants), Tx(m_hdr), B(m_overlay), B(m_font), Tx(m_bloomTex),
                    B(m_exposure), clamp, B(m_selection), B(m_lineTarget), B(m_debugLines)}) ||
        !MakeGroup(m_selectionGroup, m_selectionPass.groupLayout, kSelectionLayout,
                   {B(m_constants), B(m_objects), B(m_selection)}) ||
        !MakeGroup(m_linesClearGroup, m_linesClear.groupLayout, kLinesClearLayout,
                   {B(m_constants), B(m_lineTarget)}) ||
        !MakeGroup(m_linesDrawGroup, m_linesDraw.groupLayout, kLinesDrawLayout,
                   {B(m_constants), B(m_gNative), B(m_debugLines), B(m_lineTarget)}))
        return false;
    for (std::uint32_t i = 0; i < 2; ++i)
    {
        // Frame parity i reads history i and writes the other, which present shows.
        if (!MakeGroup(m_tsrGroups[i], m_tsr.groupLayout, kTsrLayout,
                       {B(m_constants), B(m_gNative), Tx(m_hdr), Tx(m_history[i]), clamp,
                        Tx(m_history[1 - i]), B(m_objects)}) ||
            !MakeGroup(m_presentTsrGroups[i], m_presentGroupLayout, kPresentLayout,
                       {B(m_constants), Tx(m_history[1 - i]), B(m_overlay), B(m_font),
                        Tx(m_bloomTex), B(m_exposure), clamp, B(m_selection), B(m_lineTarget),
                        B(m_debugLines)}))
            return false;
    }
    // Exposure reads A; the horizontal blur A -> B; the vertical blur B -> the texture.
    TrackedBuffer* bloomIn[3] = {&m_bloomA, &m_bloomA, &m_bloomB};
    TrackedBuffer* bloomOut[3] = {&m_bloomB, &m_bloomB, &m_bloomA};
    for (std::uint32_t i = 0; i < 3; ++i)
    {
        if (!MakeGroup(m_bloomGroups[i], m_bloom[i + 1].groupLayout, kBloomLayout,
                       {B(m_constants), Tx(m_hdr), B(*bloomIn[i]), clamp, B(*bloomOut[i]),
                        B(m_exposure), Tx(m_bloomTex)}))
            return false;
    }
    return true;
}

void LiveRenderer::DestroyBindGroups()
{
    if (m_device == nullptr)
        return;
    auto destroyGroup = [this](cyber::rhi::BindGroupHandle& group)
    {
        if (group.IsValid())
            (void)m_device->DestroyBindGroup(group);
        group = {};
    };
    destroyGroup(m_probeTraceGroup);
    for (auto& group : m_probeBlendGroups)
        destroyGroup(group);
    destroyGroup(m_gbufferGroup);
    destroyGroup(m_lightVisGroup);
    destroyGroup(m_reflectGroup);
    destroyGroup(m_glossyGroup);
    for (auto& group : m_glossyFilterGroups)
        destroyGroup(group);
    for (auto& group : m_shadeGroups)
        destroyGroup(group);
    destroyGroup(m_edgeArgsGroup);
    destroyGroup(m_edgeAaGroup);
    destroyGroup(m_edgeResolveGroup);
    destroyGroup(m_linesClearGroup);
    destroyGroup(m_linesDrawGroup);
    destroyGroup(m_selectionGroup);
    destroyGroup(m_bloomDownGroup);
    for (auto& group : m_bloomGroups)
        destroyGroup(group);
    destroyGroup(m_presentGroup);
    for (auto& group : m_tsrGroups)
        destroyGroup(group);
    for (auto& group : m_presentTsrGroups)
        destroyGroup(group);
}

namespace
{

template <typename Device, typename Buffer>
void DestroyTrackedBuffer(Device* device, Buffer& buffer)
{
    if (buffer.handle.IsValid())
        (void)device->DestroyBuffer(buffer.handle);
    buffer = {};
}

template <typename Device, typename Texture>
void DestroyTrackedTexture(Device* device, Texture& texture)
{
    if (texture.view.IsValid())
        (void)device->DestroyTextureView(texture.view);
    if (texture.handle.IsValid())
        (void)device->DestroyTexture(texture.handle);
    texture = {};
}

}  // namespace

void LiveRenderer::DestroyRenderResources()
{
    if (m_device == nullptr)
        return;
    DestroyTrackedBuffer(m_device, m_gNative);
    DestroyTrackedBuffer(m_device, m_lightVisibility);
    DestroyTrackedBuffer(m_device, m_refl);
    DestroyTrackedTexture(m_device, m_hdr);
    DestroyTrackedBuffer(m_device, m_edgeList);
    DestroyTrackedBuffer(m_device, m_edgeOut);
    DestroyTrackedBuffer(m_device, m_edgeCounter);
    DestroyTrackedBuffer(m_device, m_edgeArgsBuffer);
    DestroyTrackedBuffer(m_device, m_selection);
    DestroyTrackedBuffer(m_device, m_lineTarget);
    DestroyTrackedBuffer(m_device, m_bloomA);
    DestroyTrackedBuffer(m_device, m_bloomB);
    DestroyTrackedTexture(m_device, m_bloomTex);
    DestroyTrackedTexture(m_device, m_history[0]);
    DestroyTrackedTexture(m_device, m_history[1]);
}

void LiveRenderer::DestroyGlossyResources()
{
    if (m_device == nullptr)
        return;
    for (TrackedBuffer& buffer : m_glossyBuffers)
        DestroyTrackedBuffer(m_device, buffer);
}

void LiveRenderer::DestroyProbeResources()
{
    if (m_device == nullptr)
        return;
    DestroyTrackedTexture(m_device, m_probeIrradiance);
    DestroyTrackedTexture(m_device, m_probeDistance);
    DestroyTrackedBuffer(m_device, m_probeStates);
    DestroyTrackedBuffer(m_device, m_probeIrradianceHistory);
    DestroyTrackedBuffer(m_device, m_probeDistanceHistory);
    DestroyTrackedBuffer(m_device, m_probeRays);
}

bool LiveRenderer::SetScreenScale(float screenScale)
{
    // Render-resolution resources are allocated for the largest scale, so this
    // only changes the default the next frames use: no stall.
    m_screenScale = std::isfinite(screenScale) ? Clamp(screenScale, kMinScreenScale, 2.0f) : 1.0f;
    return true;
}

bool LiveRenderer::Resize(std::uint32_t width, std::uint32_t height)
{
    if (width == m_screenWidth && height == m_screenHeight)
        return true;
    if (!m_device->WaitIdle())
        return false;
    DestroyBindGroups();
    DestroyRenderResources();
    DestroyGlossyResources();
    m_screenWidth = width;
    m_screenHeight = height;
    UpdateSizes(m_screenScale, m_scale);
    // The probes live in world space and the exposure in the eye: a new
    // window size keeps both.
    return CreateRenderResources() && CreateGlossyResources() && CreateBindGroups();
}

bool LiveRenderer::SetMaxScale(float maxScale)
{
    maxScale = Clamp(maxScale, 0.25f, 1.0f);
    if (maxScale == m_maxScale)
        return true;
    if (!m_device->WaitIdle())
        return false;
    DestroyBindGroups();
    DestroyGlossyResources();
    m_maxScale = maxScale;
    UpdateSizes(m_screenScale, m_scale);
    return CreateGlossyResources() && CreateBindGroups();
}

bool LiveRenderer::SetQuality(const QualitySettings& quality)
{
    const QualitySettings next = Sanitize(quality);
    const bool spacingChanged = next.probeSpacing != m_quality.probeSpacing;
    const bool renderChanged = next.maxScreenScale != m_allocatedScreenScale;
    const bool raysChanged =
        std::max(next.probeRaysPerFrame, next.probeRays * 8u) != m_allocatedProbeRays;
    m_quality = next;
    if (spacingChanged)
        m_probesNeedReset = true;  // the grid is laid out again next frame
    if (m_device == nullptr || (!renderChanged && !raysChanged))
        return true;
    if (!m_device->WaitIdle())
        return false;
    DestroyBindGroups();
    bool ok = true;
    if (renderChanged)
    {
        DestroyRenderResources();
        DestroyGlossyResources();
        m_allocatedScreenScale = next.maxScreenScale;
        ok = CreateRenderResources() && CreateGlossyResources();
    }
    if (ok && raysChanged)
    {
        DestroyTrackedBuffer(m_device, m_probeRays);
        m_allocatedProbeRays = ProbeRayCapacity();
        ok = MakeBuffer(m_probeRays, std::uint64_t{m_allocatedProbeRays} * 16, 16,
                        BufferUsage::Storage, "photon probe rays");
    }
    UpdateSizes(m_screenScale, m_scale);
    return ok && CreateBindGroups();
}

void LiveRenderer::Destroy()
{
    if (m_device == nullptr)
        return;
    (void)m_device->WaitIdle();
    if (m_pipelineCache.IsValid())
    {
        (void)m_device->DestroyPipelineCache(m_pipelineCache);
        m_pipelineCache = {};
    }
    DestroyBindGroups();
    DestroyRenderResources();
    DestroyGlossyResources();
    DestroyProbeResources();
    auto destroyPass = [this](Pass& pass)
    {
        if (pass.pipeline.IsValid())
            (void)m_device->DestroyComputePipeline(pass.pipeline);
        if (pass.pipelineLayout.IsValid())
            (void)m_device->DestroyPipelineLayout(pass.pipelineLayout);
        if (pass.groupLayout.IsValid())
            (void)m_device->DestroyBindGroupLayout(pass.groupLayout);
        if (pass.shader.IsValid())
            (void)m_device->DestroyShader(pass.shader);
        pass = {};
    };
    destroyPass(m_probeTrace);
    for (Pass& pass : m_probeBlend)
        destroyPass(pass);
    destroyPass(m_gbuffer);
    destroyPass(m_lightVis);
    destroyPass(m_reflect);
    destroyPass(m_glossy);
    destroyPass(m_glossyFilter);
    destroyPass(m_shade);
    destroyPass(m_edgeArgs);
    destroyPass(m_edgeAa);
    destroyPass(m_edgeResolve);
    destroyPass(m_linesClear);
    destroyPass(m_linesDraw);
    destroyPass(m_selectionPass);
    destroyPass(m_tsr);
    for (Pass& pass : m_bloom)
        destroyPass(pass);
    if (m_presentPipeline.IsValid())
        (void)m_device->DestroyGraphicsPipeline(m_presentPipeline);
    if (m_presentPipelineLayout.IsValid())
        (void)m_device->DestroyPipelineLayout(m_presentPipelineLayout);
    if (m_presentGroupLayout.IsValid())
        (void)m_device->DestroyBindGroupLayout(m_presentGroupLayout);
    if (m_presentVs.IsValid())
        (void)m_device->DestroyShader(m_presentVs);
    if (m_presentPs.IsValid())
        (void)m_device->DestroyShader(m_presentPs);
    if (m_linearClamp.IsValid())
        (void)m_device->DestroySampler(m_linearClamp);
    if (m_linearWrap.IsValid())
        (void)m_device->DestroySampler(m_linearWrap);
    m_linearWrap = {};
    DestroyTrackedTexture(m_device, m_noise);
    for (TrackedBuffer* buffer :
         {&m_staging[0], &m_staging[1], &m_constants, &m_objects, &m_lights, &m_sky, &m_nodes,
          &m_exposure, &m_overlay, &m_font, &m_debugLines})
        DestroyTrackedBuffer(m_device, *buffer);
    if (m_timestamps.IsValid())
        (void)m_device->DestroyTimestampQueryHeap(m_timestamps);
    m_timestamps = {};
    if (m_fullscreenTriangle.IsValid())
        (void)m_device->DestroyBuffer(m_fullscreenTriangle);
    m_fullscreenTriangle = {};
    m_linearClamp = {};
    m_presentPipeline = {};
    m_presentPipelineLayout = {};
    m_presentGroupLayout = {};
    m_presentVs = {};
    m_presentPs = {};
    m_device = nullptr;
}

bool LiveRenderer::Transition(cyber::rhi::CommandList& list, TrackedBuffer& buffer,
                              ResourceState to)
{
    if (buffer.state == to && to != ResourceState::ShaderWrite)
        return true;
    const cyber::rhi::BufferBarrier barrier{buffer.handle, buffer.state, to};
    auto done = list.Barrier(Span<const cyber::rhi::BufferBarrier>(&barrier, 1));
    if (!done)
    {
        Fail("Barrier", done.Error());
        return false;
    }
    buffer.state = to;
    return true;
}

bool LiveRenderer::Transition(cyber::rhi::CommandList& list, TrackedTexture& texture,
                              ResourceState to)
{
    if (texture.state == to && to != ResourceState::ShaderWrite)
        return true;
    cyber::rhi::SubresourceRange range{};
    range.mipLevelCount = 1;
    range.layerCount = 1;
    const cyber::rhi::TextureBarrier barrier{texture.handle, range, texture.state, to};
    auto done = list.Barrier(Span<const cyber::rhi::BufferBarrier>{},
                             Span<const cyber::rhi::TextureBarrier>(&barrier, 1));
    if (!done)
    {
        Fail("Texture barrier", done.Error());
        return false;
    }
    texture.state = to;
    return true;
}

bool LiveRenderer::Prepare(cyber::rhi::CommandList& list, const Pass& pass,
                           cyber::rhi::BindGroupHandle group, std::initializer_list<Access> access,
                           const void* push, std::uint32_t pushBytes, const char* label)
{
    MarkPass(list, label);
    if (!Transition(list, m_constants, ResourceState::ConstantBuffer))
        return false;
    for (const Access& entry : access)
    {
        const ResourceState to = entry.indirect ? ResourceState::IndirectArgument
                                 : entry.write  ? ResourceState::ShaderWrite
                                                : ResourceState::ShaderRead;
        if (entry.buffer != nullptr && !Transition(list, *entry.buffer, to))
            return false;
        if (entry.texture != nullptr && !Transition(list, *entry.texture, to))
            return false;
    }
    (void)list.BeginDebugLabel(label);
    bool ok = static_cast<bool>(list.SetPipeline(pass.pipeline)) &&
              static_cast<bool>(list.SetBindGroup(cyber::rhi::BindGroupSlot::PerFrame, group));
    if (ok && push != nullptr)
        ok = static_cast<bool>(list.PushConstants(cyber::rhi::ShaderStageBit(ShaderStage::Compute),
                                                  0, Bytes(push, pushBytes)));
    return ok;
}

bool LiveRenderer::Dispatch(cyber::rhi::CommandList& list, const Pass& pass,
                            cyber::rhi::BindGroupHandle group, std::initializer_list<Access> access,
                            std::uint32_t x, std::uint32_t y, const void* push,
                            std::uint32_t pushBytes, const char* label)
{
    bool ok = Prepare(list, pass, group, access, push, pushBytes, label) &&
              static_cast<bool>(list.Dispatch(
                  cyber::rhi::DispatchArguments{std::max(x, 1u), std::max(y, 1u), 1}));
    (void)list.EndDebugLabel();
    if (!ok)
        std::fprintf(stderr, "photon: could not record %s\n", label);
    return ok;
}

bool LiveRenderer::DispatchIndirect(cyber::rhi::CommandList& list, const Pass& pass,
                                    cyber::rhi::BindGroupHandle group,
                                    std::initializer_list<Access> access, TrackedBuffer& arguments,
                                    const char* label)
{
    bool ok = Prepare(list, pass, group, access, nullptr, 0, label) &&
              Transition(list, arguments, ResourceState::IndirectArgument) &&
              static_cast<bool>(list.DispatchIndirect(arguments.handle, 0));
    (void)list.EndDebugLabel();
    if (!ok)
        std::fprintf(stderr, "photon: could not record %s\n", label);
    return ok;
}

// Lays the probe grid over the scene: the bounding box of its bounded objects
// with a probe spacing of margin, from just above an upward-facing ground
// plane. The spacing widens until the grid fits kMaxProbes. The grid stays as
// it is while it still covers the scene and is not much larger than needed,
// so objects moving around inside it never relayout (and reset) the probes.
bool LiveRenderer::UpdateProbeGrid(const Scene& scene, bool& changed)
{
    changed = false;
    bool any = false;
    Vec3 lo{};
    Vec3 hi{};
    bool hasFloor = false;
    float floorY = -3.4e38f;
    for (const SceneObject& object : scene.objects)
    {
        if (!object.visible)
            continue;
        if (object.shape == Shape::Plane)
        {
            const Affine m = ObjectToWorld(object);
            const Vec3 up = Normalize(V3(m.m[0][1], m.m[1][1], m.m[2][1]));
            if (up.y > 0.99f)
            {
                hasFloor = true;
                floorY = std::max(floorY, m.m[1][3]);
            }
            continue;
        }
        const BvhItem item = MakeBvhItem(object, 0);
        lo = any ? Min3(lo, item.lo) : item.lo;
        hi = any ? Max3(hi, item.hi) : item.hi;
        any = true;
    }
    if (!any)
    {
        changed = m_probeTotal != 0;
        m_probeTotal = 0;
        return true;
    }
    float spacing = m_quality.probeSpacing;
    Vec3 needLo = lo - V3(spacing, spacing, spacing);
    Vec3 needHi = hi + V3(spacing, spacing, spacing);
    if (hasFloor && floorY < hi.y)
        needLo.y = std::max(needLo.y, floorY + std::min(0.3f, 0.3f * spacing));
    needHi.y = std::max(needHi.y, needLo.y + spacing);
    const Vec3 extent = needHi - needLo;

    // Does the current grid still serve?
    if (m_probeTotal > 0)
    {
        const ProbeGrid& g = m_probeGrid;
        const Vec3 gridHi = V3(g.origin.x + g.spacing.x * static_cast<float>(g.counts[0] - 1),
                               g.origin.y + g.spacing.y * static_cast<float>(g.counts[1] - 1),
                               g.origin.z + g.spacing.z * static_cast<float>(g.counts[2] - 1));
        const bool covers = g.origin.x <= lo.x && g.origin.y <= std::max(lo.y, needLo.y) &&
                            g.origin.z <= lo.z && gridHi.x >= hi.x &&
                            gridHi.y >= std::min(hi.y, needHi.y) && gridHi.z >= hi.z;
        const Vec3 gridExtent = gridHi - g.origin;
        const float gridVolume = gridExtent.x * gridExtent.y * gridExtent.z;
        const float needVolume = std::max(extent.x * extent.y * extent.z, 1.0e-3f);
        if (covers && gridVolume <= 2.5f * needVolume && !m_probesNeedReset)
            return true;
    }

    std::uint32_t counts[3] = {2, 2, 2};
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        const float e[3] = {extent.x, extent.y, extent.z};
        std::uint64_t total = 1;
        for (int axis = 0; axis < 3; ++axis)
        {
            counts[axis] =
                std::max(2u, static_cast<std::uint32_t>(std::ceil(e[axis] / spacing)) + 1u);
            total *= counts[axis];
        }
        if (total <= kMaxProbes)
            break;
        spacing *= 1.08f;
    }
    ProbeGrid grid;
    grid.counts[0] = counts[0];
    grid.counts[1] = counts[1];
    grid.counts[2] = counts[2];
    // Exact fit: the outer probes sit on the needed box.
    grid.spacing = V3(extent.x / static_cast<float>(counts[0] - 1),
                      extent.y / static_cast<float>(counts[1] - 1),
                      extent.z / static_cast<float>(counts[2] - 1));
    grid.origin = needLo;
    m_probeGrid = grid;
    m_probeTotal = counts[0] * counts[1] * counts[2];
    m_probeCursor = 0;
    changed = true;
    return true;
}

bool LiveRenderer::UploadFrame(cyber::rhi::CommandList& list, const FrameDesc& frame)
{
    const Scene& scene = *frame.scene;
    TrackedBuffer& staging = m_staging[m_slot];
    const std::uint32_t objectCount = static_cast<std::uint32_t>(
        scene.objects.size() < kMaxObjects ? scene.objects.size() : kMaxObjects);

    // ---- Sky: re-integrated only when the sun changes. -----------------
    const bool skyDirty = !m_skyValid || m_skySun.elevationDegrees != scene.sun.elevationDegrees ||
                          m_skySun.azimuthDegrees != scene.sun.azimuthDegrees ||
                          m_skySun.intensity != scene.sun.intensity ||
                          m_skySun.angularRadiusDegrees != scene.sun.angularRadiusDegrees;
    if (skyDirty)
    {
        ComputeSky(SunDirection(scene.sun), scene.sun.intensity,
                   scene.sun.angularRadiusDegrees * kPi / 180.0f, m_sky_);
        m_skySun = scene.sun;
        m_skyValid = true;
        ProjectAmbient(m_sky_, SunDirection(scene.sun),
                       std::cos(scene.sun.angularRadiusDegrees * kPi / 180.0f), m_ambientSh);
        if (!m_device->WriteBuffer(staging.handle, kSkyOffset,
                                   Bytes(m_sky_.texels.data(), kSkyBytes)))
            return false;
    }

    // ---- Objects and lights. --------------------------------------------
    static GpuObject objects[kMaxObjects];
    GpuLight lights[kMaxLights]{};
    std::uint32_t lightCount = 0;
    std::uint32_t written = 0;
    std::uint32_t selectedSlots[32] = {};
    std::uint32_t selectedCount = 0;
    if (m_previousTransforms.size() != scene.objects.size())
    {
        m_previousTransforms.resize(scene.objects.size());
        for (std::size_t i = 0; i < scene.objects.size(); ++i)
            m_previousTransforms[i] = ObjectToWorld(scene.objects[i]);
    }
    // Order: unbounded shapes first, then bounded ones in BVH leaf order.
    static std::vector<BvhItem> items;
    items.clear();
    std::uint32_t order[kMaxObjects];
    std::uint32_t unbounded = 0;
    for (std::uint32_t i = 0; i < objectCount; ++i)
    {
        const SceneObject& object = scene.objects[i];
        if (!object.visible)
            continue;
        if (object.shape == Shape::Plane)
        {
            order[unbounded++] = i;
            continue;
        }
        items.push_back(MakeBvhItem(object, i));
    }
    static std::vector<GpuNode> nodes;
    nodes.clear();
    if (!items.empty())
    {
        nodes.reserve(items.size() * 2);
        nodes.push_back(GpuNode{});
        BuildBvh(items, nodes, 0, 0, static_cast<std::uint32_t>(items.size()), unbounded);
        // Depth-first order with skip links for stackless traversal on the GPU.
        static std::vector<GpuNode> flat;
        flat.clear();
        FlattenBvh(nodes, 0, flat);
        nodes.swap(flat);
    }
    const std::uint32_t total = unbounded + static_cast<std::uint32_t>(items.size());
    for (std::uint32_t k = 0; k < static_cast<std::uint32_t>(items.size()); ++k)
        order[unbounded + k] = items[k].sceneIndex;

    for (std::uint32_t slot = 0; slot < total; ++slot)
    {
        const std::uint32_t i = order[slot];
        const SceneObject& object = scene.objects[i];
        GpuObject& g = objects[written];
        const Affine inv = WorldToObject(object);
        const Affine prev = m_previousTransforms[i];
        std::memcpy(g.inv, inv.m, sizeof(g.inv));
        std::memcpy(g.prev, prev.m, sizeof(g.prev));
        BoundingSphere(object, g.bound);
        const Material& m = object.material;
        const bool emissive = MaxComponent(m.emission) > 0.0f;
        g.shape[0] = static_cast<float>(static_cast<std::uint32_t>(object.shape));
        std::uint32_t objectFlags = (object.castsShadow && !emissive) ? 0u : 1u;
        if (object.selection == Selection::Active)
            objectFlags |= 2u | 4u;  // OBJ_FLAG_SELECTED | OBJ_FLAG_ACTIVE (ADR 0042)
        else if (object.selection == Selection::Selected)
            objectFlags |= 2u;
        if (object.selection != Selection::None && selectedCount < 32u)
            selectedSlots[selectedCount++] = written;  // its index in the GPU object list
        g.shape[1] = static_cast<float>(objectFlags);
        g.shape[2] = 0.0f;
        g.shape[3] = 0.0f;
        Set4(g.baseRough, m.baseColor, m.roughness);
        Set4(g.emitMetal, m.emission, m.metallic);
        g.mat[0] = m.transmission;
        g.mat[1] = m.ior;
        g.mat[2] = static_cast<float>(static_cast<std::uint32_t>(m.pattern));
        g.mat[3] = m.patternScale;
        Set4(g.pattern, m.patternColor, m.specular);
        if (emissive && object.shape == Shape::Sphere && lightCount < kMaxLights)
        {
            GpuLight& light = lights[lightCount++];
            const Vec3 sc = object.transform.scale;
            Set4(light.posRadius, object.transform.position,
                 MaxComponent(V3(std::fabs(sc.x), std::fabs(sc.y), std::fabs(sc.z))));
            Set4(light.emission, m.emission, static_cast<float>(written));
        }
        ++written;
    }
    m_lightCount = lightCount;
    m_unboundedCount = unbounded;
    m_nodeCount = static_cast<std::uint32_t>(nodes.size());
    for (std::size_t i = 0; i < scene.objects.size(); ++i)
        m_previousTransforms[i] = ObjectToWorld(scene.objects[i]);
    if (!nodes.empty() &&
        !m_device->WriteBuffer(staging.handle, kNodesOffset,
                               Bytes(nodes.data(), sizeof(GpuNode) * nodes.size())))
        return false;

    // ---- What changed since the last frame. ----------------------------------
    bool gridChanged = false;
    if (!UpdateProbeGrid(scene, gridChanged))
        return false;
    const bool moved = frame.cameraMoved || !SameView(frame.view, m_previousView);
    const bool reset = m_resetPending || frame.resetHistory;
    if (reset || gridChanged)
        m_probesNeedReset = true;
    const bool lightChanged = skyDirty || frame.sceneAnimated || reset || gridChanged;
    // A long gap (the host was idle on a settled view) says nothing about the
    // frame rate; only intervals of a running stream count.
    float interval = 0.0f;
    if (std::isfinite(frame.deltaTime) && frame.deltaTime > 0.0f && frame.deltaTime < 0.25f)
    {
        interval = Clamp(frame.deltaTime, 1.0f / 480.0f, 0.25f);
        m_smoothDelta += (interval - m_smoothDelta) * 0.1f;
    }
    if (moved || lightChanged)
    {
        m_stillFrames = 0;
        m_stillSeconds = 0.0f;
    }
    ++m_stillFrames;
    m_stillSeconds += interval;
    if (lightChanged)
    {
        m_lightStillFrames = 0;
        m_lightStillSeconds = 0.0f;
        m_probesFrozen = false;
    }
    ++m_lightStillFrames;
    m_lightStillSeconds += interval;

    // ---- Constants. --------------------------------------------------------
    const ViewState& v = frame.view;
    const RenderSettings& s = frame.settings;
    GpuConstants c{};
    Set4(c.camPosTime, v.position, frame.time);
    Set4(c.camRight, v.right, v.tanHalfFovX);
    Set4(c.camUp, v.up, v.tanHalfFovY);
    Set4(c.camFwd, v.forward, 0.0f);
    const float sunCos = std::cos(scene.sun.angularRadiusDegrees * kPi / 180.0f);
    Set4(c.sunDir, SunDirection(scene.sun), sunCos);
    Set4(c.sunRadiance, m_sky_.sunRadiance, 1.0f);
    c.render[0] = static_cast<float>(m_outWidth);
    c.render[1] = static_cast<float>(m_outHeight);
    c.render[2] = 1.0f / static_cast<float>(m_outWidth);
    c.render[3] = 1.0f / static_cast<float>(m_outHeight);
    c.screen[0] = static_cast<float>(m_screenWidth);
    c.screen[1] = static_cast<float>(m_screenHeight);
    c.screen[2] = 1.0f / static_cast<float>(m_screenWidth);
    c.screen[3] = 1.0f / static_cast<float>(m_screenHeight);
    c.glossy[0] = static_cast<float>(m_width);
    c.glossy[1] = static_cast<float>(m_height);
    c.glossy[2] = 1.0f / static_cast<float>(m_width);
    c.glossy[3] = 1.0f / static_cast<float>(m_height);
    // Radians per render pixel; the materials filter their detail to
    // materialFootprint pixels (scaled by the host's detail bias): without a
    // temporal filter, detail finer than about a pixel and a half would
    // shimmer as the camera moves.
    c.footprint[0] = 2.0f * v.tanHalfFovY / static_cast<float>(m_outHeight);
    // Under temporal upscaling the jittered history resolves detail down to a
    // screen pixel, so materials filter to the screen pixel instead (the
    // procedural form of Unreal's TSR mip bias, log2(render / screen)):
    // filtering to the render pixel would blur away everything the upscaler
    // could rebuild.
    const float materialPixels =
        s.temporalUpscaling ? kTemporalMaterialFootprint * static_cast<float>(m_outHeight) /
                                  static_cast<float>(std::max(m_screenHeight, 1u))
                            : m_quality.materialFootprint;
    c.footprint[1] = materialPixels * std::max(s.detailBias, 0.25f);
    const float sinSun = std::sqrt(std::max(1.0f - sunCos * sunCos, 0.0f));
    c.footprint[2] = sinSun / std::max(sunCos, 1.0e-4f);
    const float minSpacing = m_probeTotal > 0
                                 ? std::min(m_probeGrid.spacing.x,
                                            std::min(m_probeGrid.spacing.y, m_probeGrid.spacing.z))
                                 : m_quality.probeSpacing;
    c.footprint[3] = Clamp(0.75f * minSpacing, 0.4f, 2.0f);
    std::uint32_t flags = 0;
    if (s.fog)
        flags |= kFlagFog;
    if (frame.sceneAnimated)
        flags |= kFlagAnimated;
    if (reset)
        flags |= kFlagReset;
    if (moved)
        flags |= kFlagCameraMoved;
    if (m_probesNeedReset)
        flags |= kFlagProbesReset;
    const bool temporal = s.temporalUpscaling;
    if (temporal)
    {
        flags |= kFlagTemporal;
        // The history starts over after a reset, a resize (new textures) or a
        // switch from the edge pass.
        if (!m_historyValid || reset || m_frameIndex == 0)
            flags |= kFlagHistoryReset;
    }
    // Auto exposure starts from scratch on the first frame.
    if (m_frameIndex == 0)
        flags |= kFlagFirstFrame;
    c.counts[0] = written;
    c.counts[1] = lightCount;
    c.counts[2] = static_cast<std::uint32_t>(m_frameIndex);
    c.counts[3] = flags;
    c.settings[0] = std::max(s.maxBounces, 1u);
    c.settings[1] = kSkyLutWidth;
    c.settings[2] = kSkyLutHeight;
    c.settings[3] = static_cast<std::uint32_t>(s.view);
    c.bvh[0] = m_unboundedCount;
    c.bvh[1] = m_nodeCount;
    c.bvh[2] = m_quality.edgeSamples;
    c.bvh[3] = temporal ? 0u : EdgeCapacity();  // the edge list is unused under temporal upscaling
    c.fog[0] = s.fogDensity;
    c.fog[1] = 0.12f;
    c.fog[2] = 0.55f;
    c.post[0] = s.exposureEv;
    c.post[1] = s.bloom;
    c.post[2] = s.sharpen;
    c.post[3] = s.vignette;
    c.timing[0] = frame.deltaTime;
    c.timing[1] = 1.8f;
    c.quality[0] = std::min(std::max(s.denoisePasses, 2u), 4u);
    c.quality[1] = frame.overlay != nullptr ? frame.overlay->lines : 0u;
    c.quality[2] = frame.overlay != nullptr ? frame.overlay->widest : 0u;
    // Developer diagnostics of temporal upscaling (tsr.hlsl, present.hlsl).
    // PHOTON_TSR_DEBUG=<frame index>: that frame shows the pass's decisions.
    static const char* tsrDebug = std::getenv("PHOTON_TSR_DEBUG");
    c.quality[3] = tsrDebug != nullptr
                       ? static_cast<std::uint32_t>(std::strtoul(tsrDebug, nullptr, 10)) + 1u
                       : 0u;
    if (m_probeTotal > 0)
    {
        const ProbeGrid& g = m_probeGrid;
        const float longest = 2.0f * Length(g.spacing);
        Set4(c.probeOrigin, g.origin, longest);
        Set4(c.probeSpacing, g.spacing, 0.1f * minSpacing);
        c.probeCounts[0] = g.counts[0];
        c.probeCounts[1] = g.counts[1];
        c.probeCounts[2] = g.counts[2];
        c.probeCounts[3] = m_probeTotal;
    }
    c.probeLayout[0] = m_quality.probeRays;
    c.probeLayout[1] = kProbesPerRow;
    c.probeParams[0] = 0.3f * minSpacing;
    const std::uint32_t rows = (kMaxProbes + kProbesPerRow - 1) / kProbesPerRow;
    c.probeAtlas[0] = static_cast<float>(kProbesPerRow * kProbeIrradianceTexels);
    c.probeAtlas[1] = static_cast<float>(rows * kProbeIrradianceTexels);
    c.probeAtlas[2] = static_cast<float>(kProbesPerRow * kProbeDistanceTexels);
    c.probeAtlas[3] = static_cast<float>(rows * kProbeDistanceTexels);
    std::memcpy(c.ambient, m_ambientSh, sizeof(c.ambient));
    // Temporal super resolution: this frame's sub-pixel jitter (Halton 2, 3,
    // centred on the pixel) and the previous frame's camera.
    if (temporal)
    {
        const std::uint32_t phase = static_cast<std::uint32_t>(m_frameIndex % kJitterPhases) + 1u;
        c.timing[2] = Halton(phase, 2) - 0.5f;
        c.timing[3] = Halton(phase, 3) - 0.5f;
    }
    const ViewState& previous = m_frameIndex > 0 ? m_previousView : v;
    Set4(c.prevCamPos, previous.position, 0.0f);
    Set4(c.prevCamRight, previous.right, previous.tanHalfFovX);
    Set4(c.prevCamUp, previous.up, previous.tanHalfFovY);
    Set4(c.prevCamFwd, previous.forward, 0.0f);

    // ---- Editor overlays (ADR 0042): selection outline and debug lines.
    const OverlayStyle& style = frame.overlayStyle;
    auto unit = [](float value, float fallback) noexcept
    { return std::isfinite(value) ? Clamp(value, 0.0f, 1.0f) : fallback; };
    c.outlineSelected[0] = unit(style.selectedColor.x, 0.0f);
    c.outlineSelected[1] = unit(style.selectedColor.y, 0.6f);
    c.outlineSelected[2] = unit(style.selectedColor.z, 1.0f);
    c.outlineSelected[3] = std::isfinite(style.outlineWidthPixels)
                               ? Clamp(style.outlineWidthPixels, 1.0f, 8.0f)
                               : 2.0f;
    c.outlineActive[0] = unit(style.activeColor.x, 0.36f);
    c.outlineActive[1] = unit(style.activeColor.y, 0.94f);
    c.outlineActive[2] = unit(style.activeColor.z, 1.0f);
    c.outlineActive[3] = unit(style.hiddenLineOpacity, 0.3f);
    m_lineCount = frame.debugLines != nullptr ? std::min(frame.debugLineCount, kMaxDebugLines) : 0u;
    c.lines[0] = m_lineCount;
    c.lines[1] = std::isfinite(style.lineWidthPixels) && style.lineWidthPixels >= 1.5f ? 2u : 1u;
    c.lines[2] = selectedCount > 0 ? 1u : 0u;
    c.lines[3] = selectedCount;
    for (std::uint32_t k = 0; k < selectedCount; ++k)
        c.selectedIds[k / 4][k % 4] = selectedSlots[k];
    m_anySelected = selectedCount > 0;
    if (m_lineCount > 0)
    {
        static GpuLine lines[kMaxDebugLines];
        for (std::uint32_t i = 0; i < m_lineCount; ++i)
        {
            const DebugLine& line = frame.debugLines[i];
            Set4(lines[i].start, line.start, 0.0f);
            Set4(lines[i].end, line.end, 0.0f);
            for (int k = 0; k < 4; ++k)
                lines[i].color[k] = unit(line.color[k], 1.0f);
        }
        if (!m_device->WriteBuffer(staging.handle, kLinesOffset,
                                   Bytes(lines, sizeof(GpuLine) * m_lineCount)))
        {
            std::fprintf(stderr, "photon: staging write failed\n");
            return false;
        }
    }

    if (!m_device->WriteBuffer(staging.handle, 0, Bytes(&c, sizeof(c))) ||
        (written > 0 && !m_device->WriteBuffer(staging.handle, kObjectsOffset,
                                               Bytes(objects, sizeof(GpuObject) * written))) ||
        (lightCount > 0 && !m_device->WriteBuffer(staging.handle, kLightsOffset,
                                                  Bytes(lights, sizeof(GpuLight) * lightCount))) ||
        (frame.overlay != nullptr &&
         !m_device->WriteBuffer(staging.handle, kOverlayOffset,
                                Bytes(frame.overlay->words, kOverlayBytes))))
    {
        std::fprintf(stderr, "photon: staging write failed\n");
        return false;
    }

    bool ok = Transition(list, staging, ResourceState::CopySource) &&
              Transition(list, m_constants, ResourceState::CopyDestination) &&
              Transition(list, m_objects, ResourceState::CopyDestination) &&
              Transition(list, m_lights, ResourceState::CopyDestination);
    ok = ok && static_cast<bool>(list.CopyBuffer(cyber::rhi::BufferCopy{
                   staging.handle, 0, m_constants.handle, 0, sizeof(GpuConstants)}));
    if (ok && written > 0)
        ok = static_cast<bool>(list.CopyBuffer(cyber::rhi::BufferCopy{
            staging.handle, kObjectsOffset, m_objects.handle, 0, sizeof(GpuObject) * written}));
    if (ok && lightCount > 0)
        ok = static_cast<bool>(list.CopyBuffer(cyber::rhi::BufferCopy{
            staging.handle, kLightsOffset, m_lights.handle, 0, sizeof(GpuLight) * lightCount}));
    if (ok && m_nodeCount > 0)
    {
        ok = Transition(list, m_nodes, ResourceState::CopyDestination) &&
             static_cast<bool>(list.CopyBuffer(cyber::rhi::BufferCopy{
                 staging.handle, kNodesOffset, m_nodes.handle, 0, sizeof(GpuNode) * m_nodeCount}));
    }
    if (ok && skyDirty)
    {
        ok = Transition(list, m_sky, ResourceState::CopyDestination) &&
             static_cast<bool>(list.CopyBuffer(
                 cyber::rhi::BufferCopy{staging.handle, kSkyOffset, m_sky.handle, 0, kSkyBytes}));
    }
    if (ok && frame.overlay != nullptr)
    {
        ok = Transition(list, m_overlay, ResourceState::CopyDestination) &&
             static_cast<bool>(list.CopyBuffer(cyber::rhi::BufferCopy{
                 staging.handle, kOverlayOffset, m_overlay.handle, 0, kOverlayBytes}));
    }
    if (ok && m_lineCount > 0)
    {
        ok = Transition(list, m_debugLines, ResourceState::CopyDestination) &&
             static_cast<bool>(list.CopyBuffer(
                 cyber::rhi::BufferCopy{staging.handle, kLinesOffset, m_debugLines.handle, 0,
                                        sizeof(GpuLine) * m_lineCount}));
    }
    m_previousView = v;
    m_resetPending = false;
    if (!ok)
        std::fprintf(stderr, "photon: could not record the frame upload\n");
    return ok;
}

void LiveRenderer::Stamp(cyber::rhi::CommandList& list, std::uint32_t marker)
{
    if (m_timestamps.IsValid())
        (void)list.WriteTimestamp(m_timestamps, m_slot * kQueriesPerSlot + marker);
}

void LiveRenderer::MarkPass(cyber::rhi::CommandList& list, const char* label)
{
    std::uint32_t& count = m_passCount[m_slot];
    if (!m_passProfiling || !m_timestamps.IsValid() || count >= kMaxProfiledPasses)
        return;
    (void)list.WriteTimestamp(m_timestamps, m_slot * kQueriesPerSlot + kQueriesPerFrame + count);
    m_passLabels[m_slot][count] = label != nullptr ? label : "";
    ++count;
}

void LiveRenderer::EndPassProfile(cyber::rhi::CommandList& list)
{
    const std::uint32_t count = m_passCount[m_slot];
    if (count == 0 || !m_timestamps.IsValid())
        return;
    (void)list.WriteTimestamp(m_timestamps, m_slot * kQueriesPerSlot + kQueriesPerFrame + count);
}

PassTimings LiveRenderer::ReadPassTimings(std::uint32_t slot, cyber::rhi::FenceHandle fence,
                                          std::uint64_t value)
{
    PassTimings t{};
    slot %= kFramesInFlight;
    const std::uint32_t count = m_passCount[slot];
    if (!m_timestamps.IsValid() || m_timestampPeriodMs <= 0.0 || value == 0 || count == 0)
        return t;
    std::uint64_t q[kMaxProfiledPasses + 1]{};
    if (!m_device->ReadTimestamps(m_timestamps, slot * kQueriesPerSlot + kQueriesPerFrame,
                                  count + 1, fence, value, Span<std::uint64_t>(q, count + 1)))
        return t;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (q[i + 1] < q[i])
            return t;
        t.passes[i].label = m_passLabels[slot][i];
        t.passes[i].milliseconds = static_cast<double>(q[i + 1] - q[i]) * m_timestampPeriodMs;
    }
    t.count = count;
    t.valid = true;
    return t;
}

GpuTimings LiveRenderer::ReadTimings(std::uint32_t slot, cyber::rhi::FenceHandle fence,
                                     std::uint64_t value)
{
    GpuTimings t{};
    if (!m_timestamps.IsValid() || m_timestampPeriodMs <= 0.0 || value == 0)
        return t;
    slot %= kFramesInFlight;
    std::uint64_t q[kQueriesPerFrame]{};
    if (!m_device->ReadTimestamps(m_timestamps, slot * kQueriesPerSlot, kQueriesPerFrame, fence,
                                  value, Span<std::uint64_t>(q, kQueriesPerFrame)))
        return t;
    for (std::uint32_t i = 1; i < kQueriesPerFrame; ++i)
    {
        if (q[i] < q[i - 1])
            return t;
    }
    auto ms = [this, &q](std::uint32_t a, std::uint32_t b)
    { return static_cast<double>(q[b] - q[a]) * m_timestampPeriodMs; };
    // Stamps: 0 start, 1 after the probes, 2 after visibility, 3 after
    // shading, 4 after the edges, 5 after bloom, 6 end.
    t.probes = ms(0, 1);
    t.visibility = ms(1, 2);
    t.lighting = ms(0, 1) + ms(2, 3);
    t.denoise = ms(3, 4);
    t.bloom = ms(4, 5);
    t.resolve = 0.0;
    t.present = ms(5, 6);
    t.total = ms(0, 6);
    t.nativePixels = m_slotNativePixels[slot];
    t.lightingPixels = m_slotLightingPixels[slot];
    t.probeRays = m_slotProbeRays[slot];
    t.valid = true;
    return t;
}

bool LiveRenderer::RecordProbes(cyber::rhi::CommandList& list, std::uint32_t first,
                                std::uint32_t count, std::uint32_t seed, float keep)
{
    std::uint32_t push[4] = {first, count, seed, 0u};
    std::memcpy(&push[3], &keep, sizeof(float));
    const std::uint32_t rays = m_quality.probeRays;
    const std::uint32_t rayGroups = (count * rays + 63u) / 64u;
    return Dispatch(list, m_probeTrace, m_probeTraceGroup,
                    {{&m_objects, nullptr, false},
                     {&m_lights, nullptr, false},
                     {&m_sky, nullptr, false},
                     {&m_nodes, nullptr, false},
                     {nullptr, &m_probeIrradiance, false},
                     {nullptr, &m_probeDistance, false},
                     {&m_probeStates, nullptr, false},
                     {&m_probeRays, nullptr, true}},
                    rayGroups, 1, push, sizeof(push), "photon probe rays") &&
           Dispatch(list, m_probeBlend[0], m_probeBlendGroups[0],
                    {{&m_probeRays, nullptr, false},
                     {nullptr, &m_probeIrradiance, true},
                     {&m_probeStates, nullptr, true},
                     {&m_probeIrradianceHistory, nullptr, true}},
                    count, 1, push, sizeof(push), "photon probe irradiance") &&
           Dispatch(list, m_probeBlend[1], m_probeBlendGroups[1],
                    {{&m_probeRays, nullptr, false},
                     {nullptr, &m_probeDistance, true},
                     {&m_probeStates, nullptr, true},
                     {&m_probeDistanceHistory, nullptr, true}},
                    count, 1, push, sizeof(push), "photon probe distance");
}

bool LiveRenderer::Record(cyber::rhi::CommandList& list, const FrameDesc& frame,
                          cyber::rhi::TextureHandle backbuffer,
                          cyber::rhi::TextureViewHandle backbufferView, std::uint32_t slot)
{
    if (frame.scene == nullptr || m_device == nullptr)
        return false;
    m_slot = slot % kFramesInFlight;
    m_passCount[m_slot] = 0;
    // This frame's render and glossy resolution. The buffers hold the largest
    // sizes, so a change only re-indexes them.
    UpdateSizes(frame.screenScale > 0.0f ? frame.screenScale : m_screenScale,
                frame.lightingScale > 0.0f ? frame.lightingScale : m_scale);
    m_slotNativePixels[m_slot] = static_cast<double>(m_outWidth) * m_outHeight;
    m_slotLightingPixels[m_slot] = static_cast<double>(m_width) * m_height;
    m_slotProbeRays[m_slot] = 0.0;
    Stamp(list, 0);
    if (!UploadFrame(list, frame))
        return false;

    // ---- Irradiance probes: only while the light changes -------------------
    if (m_probeTotal > 0)
    {
        const std::uint32_t rays = m_quality.probeRays;
        const std::uint32_t perDispatch = std::max(1u, m_allocatedProbeRays / rays);
        if (m_probesNeedReset)
        {
            // A new grid or a new scene: several updates of every probe right
            // away, each starting from the last (so light bounces build up),
            // so the very first image is lit correctly.
            const double fullRays = static_cast<double>(m_probeTotal) * rays;
            const std::uint32_t iterations = static_cast<std::uint32_t>(
                Clamp(static_cast<float>(8.0 * m_allocatedProbeRays / fullRays), 3.0f, 6.0f));
            for (std::uint32_t it = 0; it < iterations; ++it)
            {
                const float keep =
                    it == 0 ? 0.0f : static_cast<float>(it) / static_cast<float>(it + 1);
                const std::uint32_t seed = m_probeSeed++;
                for (std::uint32_t first = 0; first < m_probeTotal; first += perDispatch)
                {
                    if (!RecordProbes(list, first, std::min(perDispatch, m_probeTotal - first),
                                      seed, keep))
                        return false;
                }
            }
            m_slotProbeRays[m_slot] = static_cast<double>(iterations) * fullRays;
            m_probesNeedReset = false;
            m_probesFrozen = false;
            m_probeCursor = 0;
        }
        else if (!m_probesFrozen)
        {
            // A share of the probes per frame, round-robin. Each blends its new
            // estimate with its old one so the light it holds is about
            // kProbeMemorySeconds old whatever the frame rate and the share.
            const float share =
                std::isfinite(frame.probeShare) ? Clamp(frame.probeShare, 0.03125f, 1.0f) : 1.0f;
            const std::uint32_t count = std::min(
                m_probeTotal,
                std::max(1u, static_cast<std::uint32_t>(static_cast<float>(perDispatch) * share)));
            const float cycle =
                static_cast<float>(m_probeTotal) / static_cast<float>(count) * m_smoothDelta;
            const float keep = Clamp(std::exp(-cycle / kProbeMemorySeconds), 0.5f, 0.97f);
            if (!RecordProbes(list, m_probeCursor, count, m_probeSeed++, keep))
                return false;
            m_probeCursor = (m_probeCursor + count) % m_probeTotal;
            m_slotProbeRays[m_slot] = static_cast<double>(count) * rays;
            // Still light: once every probe has had time to converge, they stop
            // updating and the image stops changing.
            if (m_lightStillSeconds >= 4.0f * kProbeMemorySeconds + 2.0f * cycle)
                m_probesFrozen = true;
        }
    }
    else
    {
        m_probesNeedReset = false;
        m_probesFrozen = true;
    }
    Stamp(list, 1);

    // ---- Visibility, sun visibility, traced reflections --------------------
    const std::uint32_t rx = (m_outWidth + 7) / 8;
    const std::uint32_t ry = (m_outHeight + 7) / 8;
    if (!Dispatch(
            list, m_gbuffer, m_gbufferGroup,
            {{&m_objects, nullptr, false}, {&m_sky, nullptr, false}, {&m_gNative, nullptr, true}},
            rx, ry, nullptr, 0, "photon visibility") ||
        !Dispatch(list, m_lightVis, m_lightVisGroup,
                  {{&m_objects, nullptr, false},
                   {&m_gNative, nullptr, false},
                   {&m_lightVisibility, nullptr, true}},
                  rx, ry, nullptr, 0, "photon sun and occlusion") ||
        !Dispatch(list, m_reflect, m_reflectGroup,
                  {{&m_objects, nullptr, false},
                   {&m_lights, nullptr, false},
                   {&m_sky, nullptr, false},
                   {&m_nodes, nullptr, false},
                   {&m_gNative, nullptr, false},
                   {nullptr, &m_probeIrradiance, false},
                   {nullptr, &m_probeDistance, false},
                   {&m_probeStates, nullptr, false},
                   {&m_refl, nullptr, true}},
                  rx, ry, nullptr, 0, "photon reflections"))
        return false;
    Stamp(list, 2);

    // ---- Glossy reflections and shading -------------------------------------
    const std::uint32_t gx = (m_width + 7) / 8;
    const std::uint32_t gy = (m_height + 7) / 8;
    if (!Dispatch(list, m_glossy, m_glossyGroup,
                  {{&m_objects, nullptr, false},
                   {&m_lights, nullptr, false},
                   {&m_sky, nullptr, false},
                   {&m_nodes, nullptr, false},
                   {&m_gNative, nullptr, false},
                   {nullptr, &m_probeIrradiance, false},
                   {nullptr, &m_probeDistance, false},
                   {&m_probeStates, nullptr, false},
                   {&m_glossyBuffers[0], nullptr, true}},
                  gx, gy, nullptr, 0, "photon glossy"))
        return false;
    const std::uint32_t filterPasses = std::min(std::max(frame.settings.denoisePasses, 2u), 4u);
    for (std::uint32_t i = 0; i < filterPasses; ++i)
    {
        const std::uint32_t push[4] = {1u << i, 0u, 0u, 0u};
        const std::uint32_t from = i & 1u;
        if (!Dispatch(list, m_glossyFilter, m_glossyFilterGroups[from],
                      {{&m_gNative, nullptr, false},
                       {&m_glossyBuffers[from], nullptr, false},
                       {&m_glossyBuffers[1 - from], nullptr, true}},
                      gx, gy, push, sizeof(push), "photon glossy filter"))
            return false;
    }
    const std::uint32_t glossyResult = filterPasses & 1u;
    const std::uint32_t clearEdges[4] = {1u, 0u, 0u, 0u};
    if (!Dispatch(list, m_edgeArgs, m_edgeArgsGroup,
                  {{&m_edgeCounter, nullptr, true}, {&m_edgeArgsBuffer, nullptr, true}}, 1, 1,
                  clearEdges, sizeof(clearEdges), "photon edge list clear") ||
        !Dispatch(list, m_shade, m_shadeGroups[glossyResult],
                  {{&m_objects, nullptr, false},
                   {&m_lights, nullptr, false},
                   {&m_sky, nullptr, false},
                   {&m_nodes, nullptr, false},
                   {&m_gNative, nullptr, false},
                   {&m_lightVisibility, nullptr, false},
                   {&m_refl, nullptr, false},
                   {&m_glossyBuffers[glossyResult], nullptr, false},
                   {nullptr, &m_probeIrradiance, false},
                   {nullptr, &m_probeDistance, false},
                   {&m_probeStates, nullptr, false},
                   {nullptr, &m_hdr, true},
                   {&m_edgeList, nullptr, true},
                   {&m_edgeCounter, nullptr, true}},
                  rx, ry, nullptr, 0, "photon shade"))
        return false;
    Stamp(list, 3);

    // ---- Temporal super resolution, or edge anti-aliasing --------------------
    const bool temporal = frame.settings.temporalUpscaling;
    const std::uint32_t historyRead = static_cast<std::uint32_t>(m_frameIndex & 1u);
    if (temporal)
    {
        const std::uint32_t sx = (m_screenWidth + 7) / 8;
        const std::uint32_t sy = (m_screenHeight + 7) / 8;
        if (!Dispatch(list, m_tsr, m_tsrGroups[historyRead],
                      {{&m_gNative, nullptr, false},
                       {&m_objects, nullptr, false},
                       {nullptr, &m_hdr, false},
                       {nullptr, &m_history[historyRead], false},
                       {nullptr, &m_history[1 - historyRead], true}},
                      sx, sy, nullptr, 0, "photon temporal super resolution"))
            return false;
        m_historyValid = true;
    }
    else
    {
        m_historyValid = false;
    }
    const std::uint32_t buildArgs[4] = {0u, 0u, 0u, 0u};
    if (!temporal &&
        (!Dispatch(list, m_edgeArgs, m_edgeArgsGroup,
                   {{&m_edgeCounter, nullptr, true}, {&m_edgeArgsBuffer, nullptr, true}}, 1, 1,
                   buildArgs, sizeof(buildArgs), "photon edge list") ||
         !DispatchIndirect(list, m_edgeAa, m_edgeAaGroup,
                           {{&m_objects, nullptr, false},
                            {&m_lights, nullptr, false},
                            {&m_sky, nullptr, false},
                            {&m_nodes, nullptr, false},
                            {&m_gNative, nullptr, false},
                            {&m_edgeList, nullptr, false},
                            {nullptr, &m_hdr, false},
                            {&m_exposure, nullptr, false},
                            {nullptr, &m_probeIrradiance, false},
                            {nullptr, &m_probeDistance, false},
                            {&m_probeStates, nullptr, false},
                            {&m_refl, nullptr, false},
                            {&m_edgeCounter, nullptr, true},
                            {&m_edgeOut, nullptr, true}},
                           m_edgeArgsBuffer, "photon edge anti-aliasing") ||
         !DispatchIndirect(list, m_edgeResolve, m_edgeResolveGroup,
                           {{&m_edgeOut, nullptr, false},
                            {&m_edgeCounter, nullptr, true},
                            {nullptr, &m_hdr, true}},
                           m_edgeArgsBuffer, "photon edge resolve")))
        return false;
    Stamp(list, 4);

    // ---- Bloom and exposure ---------------------------------------------------
    const std::uint32_t bx = ((m_outWidth + 7) / 8 + 7) / 8;
    const std::uint32_t by = ((m_outHeight + 7) / 8 + 7) / 8;
    if (!Dispatch(list, m_bloom[0], m_bloomDownGroup,
                  {{nullptr, &m_hdr, false}, {&m_bloomA, nullptr, true}}, bx, by, nullptr, 0,
                  "photon bloom downsample") ||
        !Dispatch(list, m_bloom[1], m_bloomGroups[0],
                  {{&m_bloomA, nullptr, false}, {&m_exposure, nullptr, true}}, 1, 1, nullptr, 0,
                  "photon exposure") ||
        !Dispatch(list, m_bloom[2], m_bloomGroups[1],
                  {{&m_bloomA, nullptr, false}, {&m_bloomB, nullptr, true}}, bx, by, nullptr, 0,
                  "photon bloom blur h") ||
        !Dispatch(list, m_bloom[3], m_bloomGroups[2],
                  {{&m_bloomB, nullptr, false}, {nullptr, &m_bloomTex, true}}, bx, by, nullptr, 0,
                  "photon bloom blur v"))
        return false;
    // ---- Debug lines (ADR 0042): rasterised at the screen resolution ----------
    if (m_lineCount > 0)
    {
        const std::uint32_t sx = (m_screenWidth + 7) / 8;
        const std::uint32_t sy = (m_screenHeight + 7) / 8;
        if (!Dispatch(list, m_linesClear, m_linesClearGroup, {{&m_lineTarget, nullptr, true}}, sx,
                      sy, nullptr, 0, "photon debug lines clear") ||
            !Dispatch(list, m_linesDraw, m_linesDrawGroup,
                      {{&m_gNative, nullptr, false},
                       {&m_debugLines, nullptr, false},
                       {&m_lineTarget, nullptr, true}},
                      m_lineCount, 1, nullptr, 0, "photon debug lines"))
            return false;
    }
    // ---- Selection mask (ADR 0042): exact, unjittered, screen resolution ----
    if (m_anySelected && !Dispatch(list, m_selectionPass, m_selectionGroup,
                                   {{&m_objects, nullptr, false}, {&m_selection, nullptr, true}},
                                   (m_screenWidth + 7) / 8, (m_screenHeight + 7) / 8, nullptr, 0,
                                   "photon selection mask"))
        return false;
    Stamp(list, 5);

    // ---- Present ----------------------------------------------------------------
    MarkPass(list, "photon present");
    if (!Transition(list, m_hdr, ResourceState::ShaderRead) ||
        !Transition(list, m_selection, ResourceState::ShaderRead) ||
        !Transition(list, m_lineTarget, ResourceState::ShaderRead) ||
        !Transition(list, m_debugLines, ResourceState::ShaderRead) ||
        (temporal && !Transition(list, m_history[1 - historyRead], ResourceState::ShaderRead)) ||
        !Transition(list, m_bloomTex, ResourceState::ShaderRead) ||
        !Transition(list, m_exposure, ResourceState::ShaderRead) ||
        !Transition(list, m_overlay, ResourceState::ShaderRead) ||
        !Transition(list, m_constants, ResourceState::ConstantBuffer))
        return false;
    const cyber::rhi::TextureBarrier toTarget{backbuffer, cyber::rhi::SubresourceRange{},
                                              ResourceState::Present, ResourceState::RenderTarget};
    if (!list.Barrier(Span<const cyber::rhi::BufferBarrier>{},
                      Span<const cyber::rhi::TextureBarrier>(&toTarget, 1)))
        return false;
    cyber::rhi::ColorAttachment color{};
    color.view = backbufferView;
    color.loadOp = cyber::rhi::LoadOp::DontCare;
    color.storeOp = cyber::rhi::StoreOp::Store;
    cyber::rhi::RenderPassDesc pass{};
    pass.colorAttachments = Span<const cyber::rhi::ColorAttachment>(&color, 1);
    pass.label = "photon present";
    const bool drawn =
        static_cast<bool>(list.BeginRenderPass(pass)) &&
        static_cast<bool>(list.SetViewport(cyber::rhi::Viewport::Of(
            static_cast<float>(m_screenWidth), static_cast<float>(m_screenHeight)))) &&
        static_cast<bool>(
            list.SetScissor(cyber::rhi::ScissorRect{0, 0, m_screenWidth, m_screenHeight})) &&
        static_cast<bool>(list.SetPipeline(m_presentPipeline)) &&
        static_cast<bool>(
            list.SetBindGroup(cyber::rhi::BindGroupSlot::PerFrame,
                              temporal ? m_presentTsrGroups[historyRead] : m_presentGroup)) &&
        static_cast<bool>(list.SetVertexBuffer(0, m_fullscreenTriangle)) &&
        static_cast<bool>(list.Draw(cyber::rhi::DrawArguments{3, 1, 0, 0})) &&
        static_cast<bool>(list.EndRenderPass());
    if (!drawn)
    {
        std::fprintf(stderr, "photon: could not record the present pass\n");
        return false;
    }
    const cyber::rhi::TextureBarrier toPresent{backbuffer, cyber::rhi::SubresourceRange{},
                                               ResourceState::RenderTarget, ResourceState::Present};
    if (!list.Barrier(Span<const cyber::rhi::BufferBarrier>{},
                      Span<const cyber::rhi::TextureBarrier>(&toPresent, 1)))
        return false;

    EndPassProfile(list);
    Stamp(list, 6);
    if (m_timestamps.IsValid())
    {
        const std::uint32_t profiled = m_passCount[m_slot] > 0 ? m_passCount[m_slot] + 1 : 0;
        (void)list.ResolveTimestamps(m_timestamps, m_slot * kQueriesPerSlot,
                                     kQueriesPerFrame + profiled);
    }
    ++m_frameIndex;
    return true;
}

}  // namespace cyber::photon
