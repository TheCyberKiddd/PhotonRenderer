// cyber_photon_renderer: the Photon path tracer (cyber_photon) behind the
// stable cybergraphics C ABI.
//
// Devices are created headless: each frame is rendered into an offscreen BGRA8
// target and copied into a per-slot readback buffer in the same submission, so
// capture_screenshot only waits for the frame to finish. A host can attach a
// window at any time (set_present_target, ADR 0035): frames then render
// straight into a flip-model swapchain on it and are presented, with no
// read-back unless the host asks for one, and wait_for_next_frame paces the
// host's render thread. Scenes contain analytic shapes with PBR materials and
// a sun. Every frame is a complete image of its own (ADR 0034). The
// scalability controller (ADR 0036) holds the frame budget by steering the
// render resolution, and under CG_QUALITY_AUTO also picks the quality tier for
// the GPU and remembers it per adapter. A still view settles once its light
// probes freeze, and the device reports it as converged so hosts can stop
// rendering it.

#include "photon_display.h"

#include <cyber/core/types.h>
#include <cyber/memory/heap_allocator.h>
#include <cyber/memory/span.h>
#include <cyber/photon/live_renderer.h>
#include <cyber/photon/math.h>
#include <cyber/photon/scalability.h>
#include <cyber/photon/scene.h>
#include <cyber/platform/filesystem.h>
#include <cyber/platform/time.h>
#include <cyber/rhi/buffer.h>
#include <cyber/rhi/command_list.h>
#include <cyber/rhi/d3d12.h>
#include <cyber/rhi/device.h>
#include <cyber/rhi/resource_state.h>
#include <cyber/rhi/submission.h>
#include <cyber/rhi/swapchain.h>
#include <cyber/rhi/texture.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cybergraphics/api.h>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace photon = cyber::photon;
namespace rhi = cyber::rhi;
using cyber::core::u32;
using cyber::core::u64;
using cyber::core::usize;

struct cg_device_t;
struct cg_scene_t;

struct cg_mesh_t
{
    cg_device_t* device = nullptr;
    photon::Shape shape = photon::Shape::Sphere;
};

struct cg_material_t
{
    cg_device_t* device = nullptr;
    photon::Material material{};
};

struct cg_instance_t
{
    cg_scene_t* scene = nullptr;
    cg_mesh mesh = nullptr;
    cg_material material = nullptr;
    float transform[16]{};
    cg_uint32 flags = 0;  // CG_INSTANCE_FLAG_* (ADR 0042)
};

struct cg_view_t
{
    cg_scene_t* scene = nullptr;
    cg_view_desc desc{};
};

struct cg_scene_t
{
    cg_device_t* device = nullptr;
    photon::Scene scene{};
    std::vector<cg_instance_t*> instances;
    std::vector<cg_view_t*> views;
    // Structural edits (objects or materials changed) restart accumulation;
    // moves and sun changes keep history and let the renderer cap it locally.
    bool structureChanged = true;
    bool contentMoved = false;
    // Debug lines (ADR 0042): drawn every frame until replaced.
    std::vector<photon::DebugLine> debugLines;
};

// Display pacing for a present target (CG_PRESENT_PACING_DISPLAY): one frame
// per refresh, started just in time for it, while frames are shorter than a
// refresh. Times are platform::Clock::NowSeconds() seconds.
struct PresentPacer
{
    static constexpr u32 kHistory = 8;

    photon_plugin::DisplayTiming display{};
    double nextDisplayQuery = 0.0;
    double lastStart = 0.0;        // when wait_for_next_frame last let a frame start
    double lastTarget = 0.0;       // the refresh that frame aimed for (0: none)
    double cpuMilliseconds = 0.0;  // start to present, smoothed
    double gpuMilliseconds[kHistory]{};
    u32 gpuCount = 0;
    u32 gpuCursor = 0;

    void AddGpu(double milliseconds) noexcept
    {
        gpuMilliseconds[gpuCursor] = milliseconds;
        gpuCursor = (gpuCursor + 1) % kHistory;
        gpuCount = gpuCount < kHistory ? gpuCount + 1 : kHistory;
    }

    // The longest of the recent frames: a spike within the window is planned
    // for rather than missing its refresh.
    [[nodiscard]] double PredictedGpu() const noexcept
    {
        double peak = 0.0;
        for (u32 i = 0; i < gpuCount; ++i)
        {
            peak = std::max(peak, gpuMilliseconds[i]);
        }
        return peak;
    }

    void Reset() noexcept
    {
        lastStart = 0.0;
        lastTarget = 0.0;
        nextDisplayQuery = 0.0;
    }
};

struct cg_device_t
{
    cyber::memory::HeapAllocator heap;
    rhi::Device device;
    photon::LiveRenderer renderer;
    rhi::FenceHandle fence{};
    std::array<rhi::CommandList, photon::kFramesInFlight> lists;
    std::array<u64, photon::kFramesInFlight> slotFence{};
    std::array<rhi::BufferHandle, photon::kFramesInFlight> readback{};
    // Whether the frame in each slot was copied into its readback buffer.
    std::array<bool, photon::kFramesInFlight> slotCaptured{};
    rhi::TextureHandle target{};
    rhi::TextureViewHandle targetView{};
    u64 nextFence = 1;
    u64 serial = 0;
    int lastSlot = -1;
    u32 width = 0;
    u32 height = 0;
    u32 pitch = 0;
    // The size the offscreen target and the readback buffers were made for
    // (0: none). While presenting they are made only when needed.
    u32 targetWidth = 0;
    u32 targetHeight = 0;
    u32 readbackWidth = 0;
    u32 readbackHeight = 0;
    std::vector<unsigned char> staging;
    // Presentation (set_present_target). The swapchain is a three-image
    // flip-model ring presented with sync interval 0, never tearing.
    rhi::SwapChain swapchain;
    rhi::SwapChainFrame acquired{};  // an image acquired for a frame that was not presented
    const void* presentWindow = nullptr;
    u32 presentLatency = 1;  // frames the host may start before the GPU finished earlier ones
    u32 presentPacing = CG_PRESENT_PACING_UNLIMITED;
    u32 captureRequests = 0;  // presented frames still to copy for read-back
    u64 framesPresented = 0;
    bool occluded = false;
    double frameStart = -1.0;  // when wait_for_next_frame released the current frame
    PresentPacer pacer;
    cg_error_callback errorCallback = nullptr;
    void* errorUser = nullptr;
    photon::RenderSettings settings{};
    cg_uint32 quality = CG_QUALITY_MEDIUM;  // CG_QUALITY_*, including CG_QUALITY_AUTO
    cg_uint32 bounceOverride = 0;
    float navigationScale =
        0.0f;                    // glossy fraction while the camera moves without a budget (0: off)
    float frameBudgetMs = 0.0f;  // GPU frame budget (0: the tier's full resolution)
    photon::OverlayStyle overlayStyle{};  // selection outline and debug lines (ADR 0042)
    photon::Scalability scalability;
    // Automatic quality: the tier it starts from (remembered for this adapter),
    // the tier last written to the tier cache, and the adapter's cache key.
    photon::QualityTier autoStart = photon::QualityTier::High;
    cg_uint32 savedTier = ~0u;
    char adapterKey[160]{};
    // The tier each frame slot was recorded at: timings feed the controller
    // only for frames of the current tier.
    std::array<photon::QualityTier, photon::kFramesInFlight> slotTier{};
    float sceneTime = 0.0f;
    bool timeFromHost = false;
    float lastView[16]{};
    float lastProjection[16]{};
    bool hasLastView = false;
    std::chrono::steady_clock::time_point lastSubmit{};
    photon::GpuTimings lastGpu{};
    std::vector<cg_scene_t*> scenes;
    std::vector<cg_mesh_t*> meshes;
    std::vector<cg_material_t*> materials;
    // Pass profiling (PHOTON_PASS_PROFILE=1): per-dispatch GPU time summed
    // over the device's frames, printed to stderr when it is destroyed.
    struct PassTotal
    {
        const char* label = "";
        u32 occurrence = 0;  // the n-th dispatch with this label in a frame
        double milliseconds = 0.0;
        double peak = 0.0;
        u64 frames = 0;
    };
    std::vector<PassTotal> passTotals;
    u64 profiledFrames = 0;
};

namespace
{

// What each tier's light looks like (the rest of a tier is
// photon::SettingsForTier): the bounces the probes gather and the glossy
// reflection filter passes.
struct TierLighting
{
    u32 bounces;
    u32 glossyPasses;
};

constexpr TierLighting kTierLighting[photon::kQualityTierCount] = {
    {1, 2},  // Low
    {1, 3},  // Medium
    {1, 3},  // High
    {2, 3},  // Epic
    {3, 3},  // Cinematic
};

cg_result Notify(cg_device_t* device, cg_result result, const char* message) noexcept
{
    if (device != nullptr && device->errorCallback != nullptr)
    {
        device->errorCallback(device->errorUser, result, message);
    }
    return result;
}

bool StructOk(const void* value, usize minimumSize) noexcept
{
    if (value == nullptr)
    {
        return false;
    }
    cg_uint32 header[2];
    std::memcpy(header, value, sizeof(header));
    return header[0] >= minimumSize && header[1] >= CG_STRUCT_VERSION_1;
}

bool Finite(const float* values, usize count) noexcept
{
    for (usize i = 0; i < count; ++i)
    {
        if (!std::isfinite(values[i]))
        {
            return false;
        }
    }
    return true;
}

template <typename T>
bool Contains(const std::vector<T*>& list, const T* value) noexcept
{
    return value != nullptr && std::find(list.begin(), list.end(), value) != list.end();
}

template <typename T>
void Erase(std::vector<T*>& list, const T* value) noexcept
{
    list.erase(std::remove(list.begin(), list.end(), value), list.end());
}

// The scene settings that follow the controller's current tier.
void ApplyTierLighting(cg_device_t& device) noexcept
{
    const TierLighting& lighting = kTierLighting[static_cast<u32>(device.scalability.Tier())];
    device.settings.maxBounces =
        device.bounceOverride != 0 ? device.bounceOverride : lighting.bounces;
    device.settings.denoisePasses = lighting.glossyPasses;
}

// Hands the host's quality and budget to the controller. A fixed tier keeps
// its features and only its resolution follows the budget; CG_QUALITY_AUTO
// also moves between tiers, starting from the one remembered for the adapter.
void ApplyQuality(cg_device_t& device) noexcept
{
    photon::ScalabilityConfig config;
    config.frameBudgetMs = device.frameBudgetMs;
    config.automatic = device.quality == CG_QUALITY_AUTO;
    config.tier =
        config.automatic ? device.autoStart : static_cast<photon::QualityTier>(device.quality);
    device.scalability.Configure(config);
    ApplyTierLighting(device);
}

// Gives the renderer the current tier's frame settings. A change of the
// largest render or glossy resolution or of the probe budget reallocates
// buffers after waiting for the GPU; frames already submitted stay readable.
bool ApplyTierToRenderer(cg_device_t& device) noexcept
{
    const photon::TierSettings& tier = device.scalability.Settings();
    ApplyTierLighting(device);
    return device.renderer.SetQuality(tier.quality) &&
           device.renderer.SetMaxScale(tier.glossyScale);
}

// Column-major 4x4 (T * R * S, no shear) to Photon's position, Euler YXZ, scale.
photon::Transform Decompose(const float m[16]) noexcept
{
    photon::Transform t;
    t.position = photon::V3(m[12], m[13], m[14]);
    const float sx = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    const float sy = std::sqrt(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    const float sz = std::sqrt(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
    t.scale = photon::V3(sx, sy, sz);
    const float ix = sx > 0.0f ? 1.0f / sx : 0.0f;
    const float iy = sy > 0.0f ? 1.0f / sy : 0.0f;
    const float iz = sz > 0.0f ? 1.0f / sz : 0.0f;
    // R[row][col] with columns normalised.
    const float r02 = m[8] * iz;
    const float r12 = m[9] * iz;
    const float r22 = m[10] * iz;
    const float r10 = m[1] * ix;
    const float r11 = m[5] * iy;
    // R = Ry(yaw) * Rx(pitch) * Rz(roll):
    //   R[1][2] = -sin(pitch), R[0][2] / R[2][2] = tan(yaw), R[1][0] / R[1][1] = tan(roll)
    const float pitch = std::asin(std::clamp(-r12, -1.0f, 1.0f));
    const float yaw = std::atan2(r02, r22);
    const float roll = std::atan2(r10, r11);
    t.rotation = photon::V3(yaw, pitch, roll);
    return t;
}

// A column-major view matrix (world to camera, camera looking down -Z) and a
// projection to the renderer's camera.
photon::ViewState ToViewState(const cg_view_desc& view) noexcept
{
    // The camera's world basis is the transpose of the view's rotation; its
    // position is -R^T * t.
    const float* v = view.view;
    const photon::Vec3 right = photon::V3(v[0], v[4], v[8]);
    const photon::Vec3 up = photon::V3(v[1], v[5], v[9]);
    const photon::Vec3 back = photon::V3(v[2], v[6], v[10]);
    const photon::Vec3 t = photon::V3(v[12], v[13], v[14]);
    photon::ViewState state;
    state.right = right;
    state.up = up;
    state.forward = photon::V3(-back.x, -back.y, -back.z);
    state.position = photon::V3(-(right.x * t.x + up.x * t.y + back.x * t.z),
                                -(right.y * t.x + up.y * t.y + back.y * t.z),
                                -(right.z * t.x + up.z * t.y + back.z * t.z));
    const float px = view.projection[0];
    const float py = view.projection[5];
    state.tanHalfFovX = px != 0.0f ? 1.0f / std::fabs(px) : 1.0f;
    state.tanHalfFovY = py != 0.0f ? 1.0f / std::fabs(py) : 1.0f;
    return state;
}

photon::Material ToMaterial(const cg_pbr_material_desc& desc) noexcept
{
    photon::Material m;
    m.baseColor = photon::V3(desc.base_color[0], desc.base_color[1], desc.base_color[2]);
    m.roughness = std::clamp(desc.roughness, 0.0f, 1.0f);
    m.metallic = std::clamp(desc.metallic, 0.0f, 1.0f);
    m.emission = photon::V3(desc.emission[0], desc.emission[1], desc.emission[2]);
    m.transmission = std::clamp(desc.transmission, 0.0f, 1.0f);
    m.ior = desc.ior > 1.0f ? desc.ior : 1.0f;
    m.specular = std::max(desc.specular, 0.0f);
    m.pattern = desc.pattern <= CG_PATTERN_GRID ? static_cast<photon::Pattern>(desc.pattern)
                                                : photon::Pattern::None;
    m.patternScale = desc.pattern_scale > 0.0f ? desc.pattern_scale : 1.0f;
    m.patternColor =
        photon::V3(desc.pattern_color[0], desc.pattern_color[1], desc.pattern_color[2]);
    return m;
}

// A file in Photon's per-user data folder, %LOCALAPPDATA%\Cyber Labs\Photon
// (created when missing).
bool PhotonDataPath(const char* file, char* out, usize capacity) noexcept
{
    char base[384];
    usize length = 0;
    if (getenv_s(&length, base, sizeof(base), "LOCALAPPDATA") != 0 || length <= 1)
    {
        return false;
    }
    char directory[448];
    if (std::snprintf(directory, sizeof(directory), "%s\\Cyber Labs\\Photon", base) <= 0 ||
        !cyber::platform::CreateDirectories(directory))
    {
        return false;
    }
    const int written = std::snprintf(out, capacity, "%s\\%s", directory, file);
    return written > 0 && static_cast<usize>(written) < capacity;
}

// Per-user cache of compiled pipelines. Compiling the pipelines can take many
// seconds on some drivers; with a warm cache, device creation is near-instant.
bool PipelineCachePath(char* out, usize capacity) noexcept
{
    return PhotonDataPath("pipelines.bin", out, capacity);
}

std::FILE* OpenFile(const char* path, const char* mode) noexcept
{
#if defined(_WIN32)
    std::FILE* file = nullptr;
    return fopen_s(&file, path, mode) == 0 ? file : nullptr;
#else
    return std::fopen(path, mode);
#endif
}

// ---- Remembered quality tiers ----------------------------------------------------
//
// CG_QUALITY_AUTO keeps the tier it settled on for each adapter in
// scalability.txt next to the pipeline cache, so the next run starts there
// instead of measuring its way down (or up) again. One line per adapter:
// "<tier> <vendor id> <device id> <adapter name>".

constexpr const char* kTierCacheFile = "scalability.txt";
constexpr usize kTierLineBytes = 256;

void MakeAdapterKey(cg_device_t& device) noexcept
{
    const rhi::AdapterInfo adapter = device.device.Capabilities().adapter;
    std::snprintf(device.adapterKey, sizeof(device.adapterKey), "%04x %04x %s", adapter.vendorId,
                  adapter.deviceId, adapter.name);
}

// The tier a line holds for `key`, or false when the line is for another
// adapter or malformed.
bool ParseTierLine(const char* line, const char* key, photon::QualityTier& tier) noexcept
{
    if (line[0] < '0' || line[0] >= static_cast<char>('0' + photon::kQualityTierCount) ||
        line[1] != ' ')
    {
        return false;
    }
    char rest[kTierLineBytes];
    std::snprintf(rest, sizeof(rest), "%s", line + 2);
    rest[std::strcspn(rest, "\r\n")] = '\0';
    if (std::strcmp(rest, key) != 0)
    {
        return false;
    }
    tier = static_cast<photon::QualityTier>(line[0] - '0');
    return true;
}

void LoadRememberedTier(cg_device_t& device) noexcept
{
    char path[512];
    if (!PhotonDataPath(kTierCacheFile, path, sizeof(path)))
    {
        return;
    }
    std::FILE* file = OpenFile(path, "r");
    if (file == nullptr)
    {
        return;
    }
    char line[kTierLineBytes];
    photon::QualityTier tier{};
    while (std::fgets(line, sizeof(line), file) != nullptr)
    {
        if (ParseTierLine(line, device.adapterKey, tier))
        {
            device.autoStart = tier;
            device.savedTier = static_cast<cg_uint32>(tier);
            break;
        }
    }
    std::fclose(file);
}

// Writes the automatic tier for this adapter, keeping the other adapters'.
void RememberTier(cg_device_t& device) noexcept
{
    const auto tier = static_cast<cg_uint32>(device.scalability.Tier());
    if (device.quality != CG_QUALITY_AUTO || tier == device.savedTier ||
        device.adapterKey[0] == '\0')
    {
        return;
    }
    char path[512];
    if (!PhotonDataPath(kTierCacheFile, path, sizeof(path)))
    {
        return;
    }
    std::vector<std::array<char, kTierLineBytes>> others;
    if (std::FILE* file = OpenFile(path, "r"); file != nullptr)
    {
        std::array<char, kTierLineBytes> line{};
        photon::QualityTier unused{};
        while (std::fgets(line.data(), static_cast<int>(line.size()), file) != nullptr &&
               others.size() < 64)
        {
            if (line[0] != '#' && line[0] != '\n' &&
                !ParseTierLine(line.data(), device.adapterKey, unused))
            {
                others.push_back(line);
            }
        }
        std::fclose(file);
    }
    std::FILE* file = OpenFile(path, "w");
    if (file == nullptr)
    {
        return;
    }
    std::fputs("# Photon: quality tiers chosen automatically, one line per GPU.\n"
               "# <tier 0-4: Low Medium High Epic Cinematic> <vendor> <device> <adapter name>\n",
               file);
    for (const auto& line : others)
    {
        std::fputs(line.data(), file);
    }
    std::fprintf(file, "%u %s\n", tier, device.adapterKey);
    std::fclose(file);
    device.savedTier = tier;
}

// True when the environment variable `name` is set to anything but "0".
bool EnvironmentFlag(const char* name) noexcept
{
    char value[16];
    usize length = 0;
    return getenv_s(&length, value, sizeof(value), name) == 0 && length > 1 &&
           !(length == 2 && value[0] == '0');
}

void AccumulatePassTimings(cg_device_t& device, const photon::PassTimings& timings) noexcept
{
    if (!timings.valid)
    {
        return;
    }
    ++device.profiledFrames;
    for (u32 i = 0; i < timings.count; ++i)
    {
        const photon::PassTiming& pass = timings.passes[i];
        u32 occurrence = 0;
        for (u32 j = 0; j < i; ++j)
        {
            occurrence += std::strcmp(timings.passes[j].label, pass.label) == 0 ? 1u : 0u;
        }
        cg_device_t::PassTotal* total = nullptr;
        for (cg_device_t::PassTotal& entry : device.passTotals)
        {
            if (entry.occurrence == occurrence && std::strcmp(entry.label, pass.label) == 0)
            {
                total = &entry;
                break;
            }
        }
        if (total == nullptr)
        {
            device.passTotals.push_back(
                cg_device_t::PassTotal{pass.label, occurrence, 0.0, 0.0, 0});
            total = &device.passTotals.back();
        }
        total->milliseconds += pass.milliseconds;
        total->peak = std::max(total->peak, pass.milliseconds);
        ++total->frames;
    }
}

void PrintPassTimings(const cg_device_t& device) noexcept
{
    if (device.profiledFrames == 0)
    {
        return;
    }
    double sum = 0.0;
    std::fprintf(stderr, "photon pass profile, %llu frames, %ux%u (average / peak ms):\n",
                 static_cast<unsigned long long>(device.profiledFrames), device.width,
                 device.height);
    for (const cg_device_t::PassTotal& entry : device.passTotals)
    {
        const double average = entry.milliseconds / static_cast<double>(entry.frames);
        sum += entry.milliseconds / static_cast<double>(device.profiledFrames);
        std::fprintf(stderr, "  %-32s #%u %8.3f %8.3f  (%llu frames)\n", entry.label,
                     entry.occurrence, average, entry.peak,
                     static_cast<unsigned long long>(entry.frames));
    }
    std::fprintf(stderr, "  %-32s    %8.3f\n", "total", sum);
}

// ---- Output targets ------------------------------------------------------------
//
// A headless frame renders into `target` and is copied into its slot's readback
// buffer. A presented frame renders into a swapchain image and needs neither,
// so both are made on demand: the target for the first headless frame at a
// size, the readback buffers for the first frame that is read back.

void DestroyReadback(cg_device_t& device) noexcept
{
    for (rhi::BufferHandle& buffer : device.readback)
    {
        if (buffer.IsValid())
        {
            (void)device.device.DestroyBuffer(buffer);
            buffer = {};
        }
    }
    device.slotCaptured.fill(false);
    device.readbackWidth = 0;
    device.readbackHeight = 0;
}

void DestroyOutput(cg_device_t& device) noexcept
{
    if (device.targetView.IsValid())
    {
        (void)device.device.DestroyTextureView(device.targetView);
        device.targetView = {};
    }
    if (device.target.IsValid())
    {
        (void)device.device.DestroyTexture(device.target);
        device.target = {};
    }
    device.targetWidth = 0;
    device.targetHeight = 0;
}

void DestroyTargets(cg_device_t& device) noexcept
{
    DestroyReadback(device);
    DestroyOutput(device);
}

// Readback buffers for the device's size, unless they already match it.
cg_result EnsureReadback(cg_device_t& device) noexcept
{
    if (device.readbackWidth == device.width && device.readbackHeight == device.height &&
        device.readback[0].IsValid())
    {
        return CG_SUCCESS;
    }
    DestroyReadback(device);
    device.pitch = (device.width * 4 + 255) & ~255u;
    for (rhi::BufferHandle& buffer : device.readback)
    {
        rhi::BufferDesc bufferDesc{};
        bufferDesc.usage = rhi::BufferUsage::Readback;
        bufferDesc.sizeBytes = static_cast<u64>(device.pitch) * device.height;
        bufferDesc.label = "photon readback";
        auto created = device.device.CreateBuffer(bufferDesc);
        if (!created)
        {
            DestroyReadback(device);
            return Notify(&device, CG_ERROR_OUT_OF_MEMORY,
                          "photon: readback buffer creation failed");
        }
        buffer = created.Value();
    }
    device.staging.resize(static_cast<usize>(device.pitch) * device.height);
    device.readbackWidth = device.width;
    device.readbackHeight = device.height;
    return CG_SUCCESS;
}

// The offscreen output for headless frames, unless it already matches the size.
cg_result EnsureOutput(cg_device_t& device) noexcept
{
    if (device.target.IsValid() && device.targetWidth == device.width &&
        device.targetHeight == device.height)
    {
        return CG_SUCCESS;
    }
    DestroyOutput(device);
    rhi::TextureDesc desc{};
    desc.dimension = rhi::TextureDimension::Dim2D;
    desc.format = rhi::Format::BGRA8Unorm;
    desc.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::CopySource;
    desc.width = device.width;
    desc.height = device.height;
    desc.label = "photon output";
    auto texture = device.device.CreateTexture(desc);
    if (!texture)
    {
        return Notify(&device, CG_ERROR_OUT_OF_MEMORY, "photon: output texture creation failed");
    }
    device.target = texture.Value();

    rhi::TextureViewDesc viewDesc{};
    viewDesc.texture = device.target;
    viewDesc.format = rhi::Format::BGRA8Unorm;
    viewDesc.dimension = rhi::TextureDimension::Dim2D;
    viewDesc.range.mipLevelCount = 1;
    viewDesc.range.layerCount = 1;
    viewDesc.label = "photon output";
    auto view = device.device.CreateTextureView(viewDesc);
    if (!view)
    {
        DestroyOutput(device);
        return Notify(&device, CG_ERROR_INTERNAL, "photon: output view creation failed");
    }
    device.targetView = view.Value();
    device.targetWidth = device.width;
    device.targetHeight = device.height;
    return CG_SUCCESS;
}

cg_result CreateTargets(cg_device_t& device) noexcept
{
    if (const cg_result output = EnsureOutput(device); output != CG_SUCCESS)
    {
        return output;
    }
    if (const cg_result readback = EnsureReadback(device); readback != CG_SUCCESS)
    {
        return readback;
    }
    device.lastSlot = -1;
    return CG_SUCCESS;
}

// ---- Presentation ----------------------------------------------------------------

[[nodiscard]] bool IsPresenting(const cg_device_t& device) noexcept
{
    return device.swapchain.IsValid();
}

void ReleasePresentTarget(cg_device_t& device) noexcept
{
    if (IsPresenting(device))
    {
        (void)device.device.WaitIdle();
    }
    device.swapchain = rhi::SwapChain{};
    device.acquired = rhi::SwapChainFrame{};
    device.presentWindow = nullptr;
    device.captureRequests = 0;
    device.occluded = false;
    device.frameStart = -1.0;
    device.pacer.Reset();
}

// The swapchain's queue depth. A frame that has finished on the GPU but waits
// for its refresh must never hold the next one back (that would round a GPU
// slower than the display down to half its refresh rate), so DXGI may queue
// one frame more than the host may start ahead of the GPU.
[[nodiscard]] u32 SwapChainLatency(u32 hostLatency) noexcept
{
    return hostLatency + 1;
}

cg_result CreatePresentTarget(cg_device_t& device, const void* window) noexcept
{
    rhi::SwapChainDesc desc{};
    desc.surface.nativeWindow = window;
    desc.surface.width = device.width;
    desc.surface.height = device.height;
    // The renderer writes sRGB-encoded values into a UNORM target, as it does
    // into the offscreen output.
    desc.format = rhi::Format::BGRA8Unorm;
    desc.imageCount = 3;
    desc.presentMode = rhi::PresentMode::Mailbox;
    desc.maxFrameLatency = SwapChainLatency(device.presentLatency);
    desc.label = "photon present";
    auto created = device.device.CreateSwapChain(desc);
    if (!created)
    {
        return Notify(&device, CG_ERROR_INTERNAL,
                      "photon: the window swapchain could not be created");
    }
    device.swapchain = std::move(created.Value());
    device.acquired = rhi::SwapChainFrame{};
    device.presentWindow = window;
    device.occluded = false;
    device.frameStart = -1.0;
    device.pacer.Reset();
    return CG_SUCCESS;
}

// Refreshes the display timing the pacing follows, at most twice a second
// (the window may move to another display or the display change its mode).
void UpdateDisplayTiming(cg_device_t& device, double now) noexcept
{
    PresentPacer& pacer = device.pacer;
    if (now < pacer.nextDisplayQuery)
    {
        return;
    }
    pacer.nextDisplayQuery = now + 0.5;
    if (!photon_plugin::QueryDisplayTiming(device.presentWindow, pacer.display))
    {
        pacer.display = photon_plugin::DisplayTiming{};
    }
}

// When the next frame should start under display pacing: no earlier than
// needed to finish just before a refresh no other frame aims for. A frame that
// takes about a refresh or more starts at once.
[[nodiscard]] double PacedStart(cg_device_t& device, double now) noexcept
{
    PresentPacer& pacer = device.pacer;
    const double period = pacer.display.periodSeconds;
    if (device.presentPacing != CG_PRESENT_PACING_DISPLAY || period <= 0.0 || pacer.gpuCount == 0)
    {
        pacer.lastTarget = 0.0;
        return now;
    }
    const double work = (pacer.PredictedGpu() + pacer.cpuMilliseconds) * 1.0e-3;
    // Room for a late wake-up and a slower frame than predicted.
    const double lead = work + std::max(0.0015, 0.12 * period) + 0.15 * work;
    if (lead >= period * 0.97)
    {
        pacer.lastTarget = 0.0;
        return now;
    }
    double target = now;
    if (pacer.display.hasPhase)
    {
        // The first refresh this frame can make, then the one after the
        // refresh the previous frame aimed for.
        const double cycles = std::ceil((now + lead - pacer.display.vblankSeconds) / period);
        double refresh = pacer.display.vblankSeconds + cycles * period;
        if (pacer.lastTarget > 0.0 && refresh < pacer.lastTarget + 0.5 * period)
        {
            refresh = pacer.lastTarget + period;
        }
        pacer.lastTarget = refresh;
        target = refresh - lead;
    }
    else if (pacer.lastStart > 0.0)
    {
        // No phase to align to: one frame per refresh period.
        target = pacer.lastStart + period;
    }
    return std::max(now, target);
}

// ---- Info and devices --------------------------------------------------------

cg_result CG_CALL GetInfo(cg_plugin_info* out) noexcept
{
    if (!StructOk(out, sizeof(cg_plugin_info)))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    out->size = sizeof(cg_plugin_info);
    out->version = CG_STRUCT_VERSION_1;
    out->name = "Photon Path Tracer";
    out->capabilities =
        CG_CAPABILITY_SCENE_RENDERING | CG_CAPABILITY_SCREENSHOT | CG_CAPABILITY_RESIZE |
        CG_CAPABILITY_PBR_MATERIALS | CG_CAPABILITY_ANALYTIC_SHAPES | CG_CAPABILITY_ENVIRONMENT |
        CG_CAPABILITY_HEADLESS | CG_CAPABILITY_PROGRESSIVE | CG_CAPABILITY_FRAME_STATUS |
        CG_CAPABILITY_FRAME_CAPTURE | CG_CAPABILITY_DEBUG_LINES | CG_CAPABILITY_SELECTION_OUTLINE;
#if defined(_WIN32)
    // Presentation into a host window (ADR 0035).
    out->capabilities |= CG_CAPABILITY_PRESENT;
#endif
    return CG_SUCCESS;
}

cg_result CG_CALL DestroyDevice(cg_device device) noexcept;

cg_result CG_CALL CreateDevice(const cg_device_desc* desc, cg_device* out) noexcept
{
    if (out == nullptr)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    constexpr usize legacy = offsetof(cg_device_desc, native_window);
    if (!StructOk(desc, legacy) || desc->width < 16 || desc->height < 16 || desc->width > 16384 ||
        desc->height > 16384)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (desc->size >= sizeof(cg_device_desc) && desc->native_window != nullptr)
    {
        // Devices are created headless; a host attaches its window afterwards
        // with set_present_target, once it has one.
        return CG_ERROR_UNSUPPORTED;
    }
    const rhi::Backend* backend = rhi::D3D12Backend();
    if (backend == nullptr)
    {
        return CG_ERROR_UNSUPPORTED;
    }

    auto* device = new (std::nothrow) cg_device_t();
    if (device == nullptr)
    {
        return CG_ERROR_OUT_OF_MEMORY;
    }
    device->errorCallback = desc->error_callback;
    device->errorUser = desc->error_user_data;
    device->width = desc->width;
    device->height = desc->height;

    rhi::DeviceDesc deviceDesc{};
    deviceDesc.backend = backend;
    deviceDesc.validation = rhi::ValidationLevel::Off;
    deviceDesc.label = "Photon Path Tracer";
    auto created = rhi::Device::Create(deviceDesc, device->heap);
    if (!created)
    {
        Notify(device, CG_ERROR_UNSUPPORTED, "photon: no Direct3D 12 device");
        delete device;
        return CG_ERROR_UNSUPPORTED;
    }
    device->device = std::move(created.Value());

    MakeAdapterKey(*device);
    LoadRememberedTier(*device);
    ApplyQuality(*device);
    // The renderer is created with the tier's settings, so the first frame
    // needs no reallocation.
    const photon::TierSettings& tier = device->scalability.Settings();
    (void)device->scalability.ConsumeTierChange();
    (void)device->renderer.SetQuality(tier.quality);
    device->slotTier.fill(device->scalability.Tier());
    char cachePath[512];
    const bool hasCache = PipelineCachePath(cachePath, sizeof(cachePath));
    if (!device->renderer.Create(device->device, device->width, device->height, tier.glossyScale,
                                 device->scalability.ScreenScale(), hasCache ? cachePath : nullptr))
    {
        Notify(device, CG_ERROR_INTERNAL, "photon: renderer initialisation failed");
        DestroyDevice(device);
        return CG_ERROR_INTERNAL;
    }
    auto fence = device->device.CreateFence(rhi::FenceDesc{});
    if (!fence)
    {
        DestroyDevice(device);
        return CG_ERROR_INTERNAL;
    }
    device->fence = fence.Value();
    device->renderer.SetPassProfiling(EnvironmentFlag("PHOTON_PASS_PROFILE"));
    for (rhi::CommandList& list : device->lists)
    {
        rhi::CommandListDesc listDesc{};
        listDesc.label = "photon frame";
        auto createdList = device->device.CreateCommandList(listDesc);
        if (!createdList)
        {
            DestroyDevice(device);
            return CG_ERROR_INTERNAL;
        }
        list = std::move(createdList.Value());
    }
    if (const cg_result targets = CreateTargets(*device); targets != CG_SUCCESS)
    {
        DestroyDevice(device);
        return targets;
    }
    device->lastSubmit = std::chrono::steady_clock::now();
    *out = device;
    return CG_SUCCESS;
}

cg_result CG_CALL DestroyDevice(cg_device device) noexcept
{
    if (device == nullptr)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    (void)device->device.WaitIdle();
    PrintPassTimings(*device);
    ReleasePresentTarget(*device);
    for (cg_scene_t* scene : device->scenes)
    {
        for (cg_instance_t* instance : scene->instances)
        {
            delete instance;
        }
        for (cg_view_t* view : scene->views)
        {
            delete view;
        }
        delete scene;
    }
    for (cg_mesh_t* mesh : device->meshes)
    {
        delete mesh;
    }
    for (cg_material_t* material : device->materials)
    {
        delete material;
    }
    device->renderer.Destroy();
    DestroyTargets(*device);
    for (rhi::CommandList& list : device->lists)
    {
        list = rhi::CommandList{};
    }
    if (device->fence.IsValid())
    {
        (void)device->device.DestroyFence(device->fence);
    }
    delete device;
    return CG_SUCCESS;
}

// Resizes the renderer and drops the frames in flight and the targets made for
// the old size.
cg_result ResizeRenderer(cg_device_t& device, cg_uint32 width, cg_uint32 height) noexcept
{
    (void)device.device.WaitIdle();
    device.slotFence.fill(0);
    device.slotCaptured.fill(false);
    device.lastSlot = -1;
    DestroyTargets(device);
    device.width = width;
    device.height = height;
    if (!device.renderer.Resize(width, height))
    {
        return Notify(&device, CG_ERROR_INTERNAL, "photon: renderer resize failed");
    }
    return CG_SUCCESS;
}

// Resizes the renderer and whatever the device presents or reads back through.
// Frames in flight are dropped. While presenting, the swapchain follows and the
// offscreen output and readback buffers are made again only when needed.
cg_result ResizeTargets(cg_device_t& device, cg_uint32 width, cg_uint32 height) noexcept
{
    if (width == device.width && height == device.height)
    {
        return CG_SUCCESS;
    }
    if (const cg_result resized = ResizeRenderer(device, width, height); resized != CG_SUCCESS)
    {
        return resized;
    }
    if (IsPresenting(device))
    {
        device.acquired = rhi::SwapChainFrame{};
        if (!device.swapchain.Resize(width, height))
        {
            return Notify(&device, CG_ERROR_INTERNAL,
                          "photon: the window swapchain could not be resized");
        }
        return CG_SUCCESS;
    }
    return CreateTargets(device);
}

cg_result CG_CALL ResizeDevice(cg_device device, cg_uint32 width, cg_uint32 height) noexcept
{
    if (device == nullptr || width < 16 || height < 16 || width > 16384 || height > 16384)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    return ResizeTargets(*device, width, height);
}

// ---- Scenes, views, resources --------------------------------------------------

cg_result CG_CALL CreateScene(cg_device device, const cg_scene_desc* desc, cg_scene* out) noexcept
{
    if (device == nullptr || out == nullptr || !StructOk(desc, sizeof(cg_scene_desc)))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    auto* scene = new (std::nothrow) cg_scene_t();
    if (scene == nullptr)
    {
        return CG_ERROR_OUT_OF_MEMORY;
    }
    scene->device = device;
    device->scenes.push_back(scene);
    *out = scene;
    return CG_SUCCESS;
}

cg_result CG_CALL DestroyScene(cg_device device, cg_scene scene) noexcept
{
    if (device == nullptr || !Contains(device->scenes, scene))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (!scene->instances.empty() || !scene->views.empty())
    {
        return CG_ERROR_INVALID_STATE;
    }
    Erase(device->scenes, scene);
    delete scene;
    return CG_SUCCESS;
}

bool ViewDescOk(const cg_view_desc* desc) noexcept
{
    return StructOk(desc, sizeof(cg_view_desc)) && Finite(desc->view, 16) &&
           Finite(desc->projection, 16);
}

cg_result CG_CALL CreateView(cg_scene scene, const cg_view_desc* desc, cg_view* out) noexcept
{
    if (scene == nullptr || out == nullptr || !ViewDescOk(desc))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    auto* view = new (std::nothrow) cg_view_t();
    if (view == nullptr)
    {
        return CG_ERROR_OUT_OF_MEMORY;
    }
    view->scene = scene;
    view->desc = *desc;
    scene->views.push_back(view);
    *out = view;
    return CG_SUCCESS;
}

cg_result CG_CALL UpdateView(cg_view view, const cg_view_desc* desc) noexcept
{
    if (view == nullptr || !ViewDescOk(desc))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    view->desc = *desc;
    return CG_SUCCESS;
}

cg_result CG_CALL DestroyView(cg_scene scene, cg_view view) noexcept
{
    if (scene == nullptr || !Contains(scene->views, view))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    Erase(scene->views, view);
    delete view;
    return CG_SUCCESS;
}

cg_result CG_CALL CreateMesh(cg_device device, const cg_mesh_desc* desc, cg_mesh* out) noexcept
{
    (void)desc;
    if (out != nullptr)
    {
        *out = nullptr;
    }
    // The path tracer renders analytic shapes only (create_shape_mesh).
    return Notify(device, CG_ERROR_UNSUPPORTED,
                  "photon: triangle meshes are not supported; use create_shape_mesh");
}

cg_result CG_CALL CreateShapeMesh(cg_device device, const cg_shape_desc* desc,
                                  cg_mesh* out) noexcept
{
    if (device == nullptr || out == nullptr || !StructOk(desc, sizeof(cg_shape_desc)) ||
        desc->shape > CG_SHAPE_CYLINDER)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    auto* mesh = new (std::nothrow) cg_mesh_t();
    if (mesh == nullptr)
    {
        return CG_ERROR_OUT_OF_MEMORY;
    }
    mesh->device = device;
    mesh->shape = static_cast<photon::Shape>(desc->shape);
    device->meshes.push_back(mesh);
    *out = mesh;
    return CG_SUCCESS;
}

bool MeshInUse(cg_device device, cg_mesh mesh) noexcept
{
    for (cg_scene_t* scene : device->scenes)
    {
        for (cg_instance_t* instance : scene->instances)
        {
            if (instance->mesh == mesh)
            {
                return true;
            }
        }
    }
    return false;
}

cg_result CG_CALL DestroyMesh(cg_device device, cg_mesh mesh) noexcept
{
    if (device == nullptr || !Contains(device->meshes, mesh))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (MeshInUse(device, mesh))
    {
        return CG_ERROR_INVALID_STATE;
    }
    Erase(device->meshes, mesh);
    delete mesh;
    return CG_SUCCESS;
}

void MarkMaterialChanged(cg_device device, cg_material material) noexcept
{
    for (cg_scene_t* scene : device->scenes)
    {
        for (cg_instance_t* instance : scene->instances)
        {
            if (instance->material == material)
            {
                scene->contentMoved = true;
            }
        }
    }
}

void MarkMaterialUsers(cg_device device, cg_material material) noexcept
{
    for (cg_scene_t* scene : device->scenes)
    {
        for (cg_instance_t* instance : scene->instances)
        {
            if (instance->material == material)
            {
                scene->structureChanged = true;
            }
        }
    }
}

cg_result CG_CALL CreateMaterial(cg_device device, const cg_material_desc* desc,
                                 cg_material* out) noexcept
{
    if (device == nullptr || out == nullptr || !StructOk(desc, sizeof(cg_material_desc)) ||
        !Finite(desc->base_color, 4))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    auto* material = new (std::nothrow) cg_material_t();
    if (material == nullptr)
    {
        return CG_ERROR_OUT_OF_MEMORY;
    }
    material->device = device;
    material->material.baseColor =
        photon::V3(desc->base_color[0], desc->base_color[1], desc->base_color[2]);
    device->materials.push_back(material);
    *out = material;
    return CG_SUCCESS;
}

cg_result CG_CALL UpdateMaterial(cg_material material, const cg_material_desc* desc) noexcept
{
    if (material == nullptr || !StructOk(desc, sizeof(cg_material_desc)) ||
        !Finite(desc->base_color, 4))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    material->material.baseColor =
        photon::V3(desc->base_color[0], desc->base_color[1], desc->base_color[2]);
    MarkMaterialUsers(material->device, material);
    return CG_SUCCESS;
}

bool PbrDescOk(const cg_pbr_material_desc* desc) noexcept
{
    return StructOk(desc, sizeof(cg_pbr_material_desc)) && Finite(desc->base_color, 3) &&
           Finite(desc->emission, 3) && Finite(desc->pattern_color, 3) &&
           std::isfinite(desc->roughness) && std::isfinite(desc->metallic) &&
           std::isfinite(desc->transmission) && std::isfinite(desc->ior) &&
           std::isfinite(desc->specular) && std::isfinite(desc->pattern_scale);
}

cg_result CG_CALL CreatePbrMaterial(cg_device device, const cg_pbr_material_desc* desc,
                                    cg_material* out) noexcept
{
    if (device == nullptr || out == nullptr || !PbrDescOk(desc))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    auto* material = new (std::nothrow) cg_material_t();
    if (material == nullptr)
    {
        return CG_ERROR_OUT_OF_MEMORY;
    }
    material->device = device;
    material->material = ToMaterial(*desc);
    device->materials.push_back(material);
    *out = material;
    return CG_SUCCESS;
}

cg_result CG_CALL UpdatePbrMaterial(cg_material material, const cg_pbr_material_desc* desc) noexcept
{
    if (material == nullptr || !PbrDescOk(desc))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    const photon::Material updated = ToMaterial(*desc);
    static_assert(std::is_trivially_copyable_v<photon::Material>, "materials compare bytewise");
    if (std::memcmp(&updated, &material->material, sizeof(updated)) == 0)
    {
        return CG_SUCCESS;  // hosts re-send unchanged materials with every transform
    }
    material->material = updated;
    // A new colour or roughness changes the light, not the scene's structure:
    // the probes refresh as they do for moved objects, and the temporal
    // history is kept (a structural change would restart both every frame
    // of a drag in a colour field).
    MarkMaterialChanged(material->device, material);
    return CG_SUCCESS;
}

bool MaterialInUse(cg_device device, cg_material material) noexcept
{
    for (cg_scene_t* scene : device->scenes)
    {
        for (cg_instance_t* instance : scene->instances)
        {
            if (instance->material == material)
            {
                return true;
            }
        }
    }
    return false;
}

cg_result CG_CALL DestroyMaterial(cg_device device, cg_material material) noexcept
{
    if (device == nullptr || !Contains(device->materials, material))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (MaterialInUse(device, material))
    {
        return CG_ERROR_INVALID_STATE;
    }
    Erase(device->materials, material);
    delete material;
    return CG_SUCCESS;
}

bool InstanceDescOk(cg_device device, const cg_instance_desc* desc) noexcept
{
    // Hosts built before the selection flags pass the shorter struct.
    return StructOk(desc, offsetof(cg_instance_desc, flags)) &&
           Contains(device->meshes, desc->mesh) && Contains(device->materials, desc->material) &&
           Finite(desc->transform, 16);
}

// The selection flags, when the host's struct has them (0 otherwise). Only
// the outline reads them: a selection change never restarts lighting.
cg_uint32 InstanceFlags(const cg_instance_desc* desc) noexcept
{
    if (desc->size < offsetof(cg_instance_desc, flags) + sizeof(cg_uint32))
    {
        return 0;
    }
    return desc->flags & (CG_INSTANCE_FLAG_SELECTED | CG_INSTANCE_FLAG_ACTIVE);
}

cg_result CG_CALL CreateInstance(cg_scene scene, const cg_instance_desc* desc,
                                 cg_instance* out) noexcept
{
    if (scene == nullptr || out == nullptr || !InstanceDescOk(scene->device, desc))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    auto* instance = new (std::nothrow) cg_instance_t();
    if (instance == nullptr)
    {
        return CG_ERROR_OUT_OF_MEMORY;
    }
    instance->scene = scene;
    instance->mesh = desc->mesh;
    instance->material = desc->material;
    std::memcpy(instance->transform, desc->transform, sizeof(instance->transform));
    instance->flags = InstanceFlags(desc);
    scene->instances.push_back(instance);
    scene->structureChanged = true;
    *out = instance;
    return CG_SUCCESS;
}

cg_result CG_CALL UpdateInstance(cg_instance instance, const cg_instance_desc* desc) noexcept
{
    if (instance == nullptr || !InstanceDescOk(instance->scene->device, desc))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (instance->mesh != desc->mesh || instance->material != desc->material)
    {
        instance->scene->structureChanged = true;
    }
    if (std::memcmp(instance->transform, desc->transform, sizeof(instance->transform)) != 0)
    {
        instance->scene->contentMoved = true;
    }
    instance->mesh = desc->mesh;
    instance->material = desc->material;
    std::memcpy(instance->transform, desc->transform, sizeof(instance->transform));
    instance->flags = InstanceFlags(desc);
    return CG_SUCCESS;
}

cg_result CG_CALL DrawDebugLines(cg_scene scene, const cg_debug_line* lines,
                                 cg_uint32 lineCount) noexcept
{
    if (scene == nullptr || (lineCount > 0 && lines == nullptr))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (lineCount > photon::kMaxDebugLines)
    {
        return CG_ERROR_LIMIT_EXCEEDED;
    }
    for (cg_uint32 i = 0; i < lineCount; ++i)
    {
        const cg_debug_line& line = lines[i];
        if (!StructOk(&line, sizeof(cg_debug_line)) || !Finite(line.start, 3) ||
            !Finite(line.end, 3) || !Finite(line.color, 4))
        {
            return CG_ERROR_INVALID_ARGUMENT;
        }
    }
    scene->debugLines.resize(lineCount);
    for (cg_uint32 i = 0; i < lineCount; ++i)
    {
        photon::DebugLine& out = scene->debugLines[i];
        out.start = photon::V3(lines[i].start[0], lines[i].start[1], lines[i].start[2]);
        out.end = photon::V3(lines[i].end[0], lines[i].end[1], lines[i].end[2]);
        std::memcpy(out.color, lines[i].color, sizeof(out.color));
    }
    return CG_SUCCESS;
}

cg_result CG_CALL DestroyInstance(cg_scene scene, cg_instance instance) noexcept
{
    if (scene == nullptr || !Contains(scene->instances, instance))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    Erase(scene->instances, instance);
    scene->structureChanged = true;
    delete instance;
    return CG_SUCCESS;
}

cg_result CG_CALL SetEnvironment(cg_scene scene, const cg_environment_desc* desc) noexcept
{
    if (scene == nullptr || !StructOk(desc, sizeof(cg_environment_desc)) ||
        !Finite(desc->sun_direction, 3) || !std::isfinite(desc->sun_intensity) ||
        !std::isfinite(desc->sun_angular_radius_radians))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    const float x = desc->sun_direction[0];
    const float y = desc->sun_direction[1];
    const float z = desc->sun_direction[2];
    const float length = std::sqrt(x * x + y * y + z * z);
    if (length <= 1e-6f)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    constexpr float kDegrees = 57.29577951f;
    photon::Sun& sun = scene->scene.sun;
    sun.elevationDegrees = std::asin(std::clamp(y / length, -1.0f, 1.0f)) * kDegrees;
    sun.azimuthDegrees = std::atan2(x / length, z / length) * kDegrees;
    sun.intensity = std::max(desc->sun_intensity, 0.0f);
    sun.angularRadiusDegrees =
        std::clamp(desc->sun_angular_radius_radians * kDegrees, 0.01f, 10.0f);
    scene->contentMoved = true;
    return CG_SUCCESS;
}

cg_result CG_CALL SetRenderSettings(cg_device device, const cg_render_settings* settings) noexcept
{
    // Hosts built before navigation_lighting_scale pass the shorter struct.
    constexpr usize kVersion1Size = offsetof(cg_render_settings, navigation_lighting_scale);
    if (device == nullptr || !StructOk(settings, kVersion1Size) ||
        settings->quality > CG_QUALITY_AUTO || settings->max_bounces > 6 ||
        !std::isfinite(settings->exposure_ev) || !std::isfinite(settings->time_seconds))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    const bool qualityChanged = settings->quality != device->quality;
    device->quality = settings->quality;
    device->bounceOverride = settings->max_bounces;
    device->settings.exposureEv = settings->exposure_ev;
    device->sceneTime = settings->time_seconds;
    device->timeFromHost = true;
    // Appended fields, each read only when the host's struct covers it.
    if (settings->size >= offsetof(cg_render_settings, reserved_style) + sizeof(float))
    {
        // ADR 0042. Zero (a host that never set them) keeps the defaults.
        const photon::OverlayStyle defaults{};
        photon::OverlayStyle& style = device->overlayStyle;
        auto colour = [](const float in[3], photon::Vec3 fallback) noexcept
        {
            if (!Finite(in, 3) || (in[0] == 0.0f && in[1] == 0.0f && in[2] == 0.0f))
                return fallback;
            return photon::V3(std::clamp(in[0], 0.0f, 1.0f), std::clamp(in[1], 0.0f, 1.0f),
                              std::clamp(in[2], 0.0f, 1.0f));
        };
        style.selectedColor = colour(settings->selection_color, defaults.selectedColor);
        style.activeColor = colour(settings->active_color, defaults.activeColor);
        const float width = settings->outline_width_px;
        style.outlineWidthPixels = std::isfinite(width) && width > 0.0f
                                       ? std::clamp(width, 1.0f, 8.0f)
                                       : defaults.outlineWidthPixels;
        const float hidden = settings->hidden_line_opacity;
        style.hiddenLineOpacity = std::isfinite(hidden) && hidden > 0.0f
                                      ? std::clamp(hidden, 0.0f, 1.0f)
                                      : defaults.hiddenLineOpacity;
        const float lineWidth = settings->debug_line_width_px;
        style.lineWidthPixels = std::isfinite(lineWidth) && lineWidth > 0.0f
                                    ? std::clamp(lineWidth, 1.0f, 2.0f)
                                    : defaults.lineWidthPixels;
    }
    if (settings->size >= offsetof(cg_render_settings, navigation_lighting_scale) + sizeof(float))
    {
        const float navigation = settings->navigation_lighting_scale;
        device->navigationScale =
            std::isfinite(navigation) ? std::clamp(navigation, 0.0f, 1.0f) : 0.0f;
    }
    if (settings->size >= offsetof(cg_render_settings, frame_budget_ms) + sizeof(float))
    {
        const float budget = settings->frame_budget_ms;
        device->frameBudgetMs =
            std::isfinite(budget) && budget > 0.0f ? std::clamp(budget, 2.0f, 1000.0f) : 0.0f;
    }
    ApplyQuality(*device);
    if (qualityChanged)
    {
        // A host's quality change drops the frames in flight (hosts expect
        // it, as with a resize).
        (void)device->device.WaitIdle();
        device->slotFence.fill(0);
        if (device->scalability.ConsumeTierChange() && !ApplyTierToRenderer(*device))
        {
            return Notify(device, CG_ERROR_INTERNAL, "photon: quality change failed");
        }
    }
    return CG_SUCCESS;
}

cg_result CG_CALL GetFrameInfo(cg_device device, cg_frame_info* out) noexcept
{
    // Hosts built before the per-stage timings, or before the quality tier,
    // pass a shorter struct; each part is written only when it is covered.
    constexpr usize kVersion1Size = offsetof(cg_frame_info, gpu_visibility_ms);
    constexpr usize kStagesSize = offsetof(cg_frame_info, quality_tier);
    if (device == nullptr || !StructOk(out, kVersion1Size))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    const bool stages = out->size >= kStagesSize;
    const bool tier = out->size >= sizeof(cg_frame_info);
    out->size = tier ? static_cast<cg_uint32>(sizeof(cg_frame_info))
                     : static_cast<cg_uint32>(stages ? kStagesSize : kVersion1Size);
    if (tier)
    {
        out->quality_tier = static_cast<cg_uint32>(device->scalability.Tier());
    }
    out->version = CG_STRUCT_VERSION_1;
    out->frames_submitted = device->serial;
    out->accumulated_frames = device->renderer.StillFrames();
    out->converged = device->renderer.Settled() ? 1u : 0u;
    out->render_width = device->renderer.OutputWidth();
    out->render_height = device->renderer.OutputHeight();
    const photon::GpuTimings& gpu = device->lastGpu;
    out->gpu_milliseconds = gpu.valid ? static_cast<float>(gpu.total) : 0.0f;
    if (stages)
    {
        out->gpu_visibility_ms = gpu.valid ? static_cast<float>(gpu.visibility) : 0.0f;
        out->gpu_lighting_ms = gpu.valid ? static_cast<float>(gpu.lighting) : 0.0f;
        out->gpu_denoise_ms = gpu.valid ? static_cast<float>(gpu.denoise) : 0.0f;
        out->gpu_post_ms =
            gpu.valid ? static_cast<float>(gpu.bloom + gpu.resolve + gpu.present) : 0.0f;
    }
    return CG_SUCCESS;
}

cg_result CG_CALL QueryFrameStatus(cg_device device, cg_frame_status* out) noexcept
{
    // Hosts built before presentation pass the shorter struct.
    constexpr usize kVersion1Size = offsetof(cg_frame_status, frames_presented);
    if (device == nullptr || !StructOk(out, kVersion1Size))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    const bool present = out->size >= sizeof(cg_frame_status);
    // Frame n (counting from zero) signals fence value n + 1, so the fence's
    // completed value is the number of finished frames.
    const u64 completed = std::min<u64>(device->device.FenceValue(device->fence), device->serial);
    out->size = present ? static_cast<cg_uint32>(sizeof(cg_frame_status))
                        : static_cast<cg_uint32>(kVersion1Size);
    out->version = CG_STRUCT_VERSION_1;
    out->frames_submitted = device->serial;
    out->frames_completed = completed;
    out->latest_ready =
        device->lastSlot >= 0 && completed >= device->slotFence[static_cast<u32>(device->lastSlot)]
            ? 1u
            : 0u;
    out->reserved = 0;
    if (present)
    {
        out->frames_presented = device->framesPresented;
        out->present_flags =
            (IsPresenting(*device) ? CG_PRESENT_STATUS_ATTACHED : 0u) |
            (IsPresenting(*device) && device->occluded ? CG_PRESENT_STATUS_OCCLUDED : 0u);
        const double period = device->pacer.display.periodSeconds;
        out->refresh_millihertz = IsPresenting(*device) && period > 0.0
                                      ? static_cast<cg_uint32>(std::lround(1000.0 / period))
                                      : 0u;
    }
    return CG_SUCCESS;
}

// ---- Presentation entries ------------------------------------------------------------

cg_result CG_CALL SetPresentTarget(cg_device device, const cg_present_target_desc* desc) noexcept
{
    if (device == nullptr || !StructOk(desc, sizeof(cg_present_target_desc)))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (desc->native_window == nullptr)
    {
        // Headless again: the next frame renders into the offscreen output.
        ReleasePresentTarget(*device);
        return CG_SUCCESS;
    }
    if (desc->width < 16 || desc->height < 16 || desc->width > 16384 || desc->height > 16384 ||
        desc->max_frame_latency > 3 || desc->pacing > CG_PRESENT_PACING_DISPLAY ||
        !photon_plugin::IsNativeWindow(desc->native_window))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    const u32 latency = desc->max_frame_latency == 0 ? 1u : desc->max_frame_latency;
    device->presentPacing = desc->pacing;
    if (IsPresenting(*device) && device->presentWindow == desc->native_window)
    {
        // The same window: follow its size and the latency.
        if (const cg_result resized = ResizeTargets(*device, desc->width, desc->height);
            resized != CG_SUCCESS)
        {
            return resized;
        }
        if (latency != device->presentLatency)
        {
            device->presentLatency = latency;
            if (!device->swapchain.SetMaximumFrameLatency(SwapChainLatency(latency)))
            {
                return Notify(device, CG_ERROR_INTERNAL,
                              "photon: the frame latency could not be changed");
            }
        }
        return CG_SUCCESS;
    }
    // A new window: the old swapchain goes first (a window holds one), then the
    // device takes the window's size and a swapchain is made on it. Frames in
    // flight went to the old target and are dropped; the offscreen output and
    // the readback memory go until a headless or captured frame needs them.
    ReleasePresentTarget(*device);
    device->presentLatency = latency;
    if (desc->width != device->width || desc->height != device->height)
    {
        if (const cg_result resized = ResizeRenderer(*device, desc->width, desc->height);
            resized != CG_SUCCESS)
        {
            return resized;
        }
    }
    else
    {
        (void)device->device.WaitIdle();
        device->slotFence.fill(0);
        device->lastSlot = -1;
        DestroyTargets(*device);
    }
    return CreatePresentTarget(*device, desc->native_window);
}

cg_result CG_CALL WaitForNextFrame(cg_device device, cg_uint32 timeoutMs) noexcept
{
    if (device == nullptr)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (!IsPresenting(*device))
    {
        return CG_ERROR_INVALID_STATE;
    }
    const double begin = cyber::platform::Clock::NowSeconds();
    const double deadline = begin + static_cast<double>(timeoutMs) * 1.0e-3;
    const auto remaining = [&]() noexcept
    {
        const double left = deadline - cyber::platform::Clock::NowSeconds();
        return left > 0.0 ? static_cast<u64>(left * 1.0e9) : u64{0};
    };

    // 1. Room in the swapchain's present queue (the DXGI frame-latency
    //    waitable object).
    const auto queued = device->swapchain.WaitForNextFrame(remaining());
    if (!queued)
    {
        if (queued.Error().code == cyber::core::ErrorCode::Busy)
        {
            return CG_ERROR_TIMEOUT;
        }
        return Notify(device, CG_ERROR_INTERNAL, "photon: waiting for the window swapchain failed");
    }
    // 2. The host starts at most `presentLatency` frames ahead of the GPU: with
    //    the default of one, a frame starts only once the previous one has
    //    finished, so its input is as fresh as the GPU allows.
    if (device->serial >= device->presentLatency)
    {
        const u64 needed = device->serial - (device->presentLatency - 1);
        if (device->device.FenceValue(device->fence) < needed)
        {
            const auto finished = device->device.WaitFence(device->fence, needed, remaining());
            if (!finished)
            {
                if (finished.Error().code == cyber::core::ErrorCode::NotFound)
                {
                    return CG_ERROR_TIMEOUT;
                }
                return Notify(device, CG_ERROR_INTERNAL,
                              "photon: waiting for the previous frame failed");
            }
        }
    }
    // 3. Display pacing: no more frames than the display shows, each started
    //    just in time for its refresh.
    double now = cyber::platform::Clock::NowSeconds();
    if (device->presentPacing == CG_PRESENT_PACING_DISPLAY)
    {
        UpdateDisplayTiming(*device, now);
        const double start = PacedStart(*device, now);
        if (start > now)
        {
            if (start > deadline)
            {
                cyber::platform::SleepUntilSeconds(deadline);
                device->pacer.lastTarget = 0.0;
                return CG_ERROR_TIMEOUT;
            }
            cyber::platform::SleepUntilSeconds(start);
            now = cyber::platform::Clock::NowSeconds();
        }
    }
    device->pacer.lastStart = now;
    device->frameStart = now;
    return CG_SUCCESS;
}

cg_result CG_CALL RequestFrameCapture(cg_device device, cg_uint32 frameCount) noexcept
{
    if (device == nullptr)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    device->captureRequests = frameCount;
    return CG_SUCCESS;
}

// ---- Frames ----------------------------------------------------------------------

cg_result CG_CALL SubmitFrame(cg_device device, cg_scene scene, cg_view view) noexcept
{
    if (device == nullptr || !Contains(device->scenes, scene) || view == nullptr ||
        view->scene != scene)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }

    const u32 slot = static_cast<u32>(device->serial % photon::kFramesInFlight);
    if (device->slotFence[slot] != 0)
    {
        if (!device->device.WaitFence(device->fence, device->slotFence[slot]))
        {
            return Notify(device, CG_ERROR_INTERNAL, "photon: waiting for a frame failed");
        }
        device->lastGpu =
            device->renderer.ReadTimings(slot, device->fence, device->slotFence[slot]);
        if (device->renderer.PassProfiling())
        {
            AccumulatePassTimings(*device, device->renderer.ReadPassTimings(
                                               slot, device->fence, device->slotFence[slot]));
        }
        // A frame recorded before a tier change measured the old tier: it
        // would teach the new tier's cost model the wrong cost.
        if (device->slotTier[slot] == device->scalability.Tier())
        {
            device->scalability.OnFrame(device->lastGpu, static_cast<double>(device->width) *
                                                             static_cast<double>(device->height));
        }
        if (device->lastGpu.valid)
        {
            device->pacer.AddGpu(static_cast<double>(device->lastGpu.total));
        }
    }
    // The controller moved to another tier (automatic quality): the renderer
    // takes its settings before this frame, and the choice is remembered for
    // this GPU.
    if (device->scalability.ConsumeTierChange())
    {
        if (!ApplyTierToRenderer(*device))
        {
            return Notify(device, CG_ERROR_INTERNAL, "photon: quality tier change failed");
        }
        RememberTier(*device);
    }
    device->slotTier[slot] = device->scalability.Tier();

    // Where this frame goes: the window's next swapchain image, or the
    // offscreen output. A presented frame is copied for read-back only when
    // the host asked for it.
    const bool presenting = IsPresenting(*device);
    const bool capture = !presenting || device->captureRequests > 0;
    if (!presenting)
    {
        if (const cg_result output = EnsureOutput(*device); output != CG_SUCCESS)
        {
            return output;
        }
    }
    if (capture)
    {
        if (const cg_result readback = EnsureReadback(*device); readback != CG_SUCCESS)
        {
            return readback;
        }
    }
    rhi::TextureHandle backbuffer = device->target;
    rhi::TextureViewHandle backbufferView = device->targetView;
    if (presenting)
    {
        if (!device->acquired.valid)
        {
            auto image = device->swapchain.AcquireNextImage();
            if (!image)
            {
                return Notify(device, CG_ERROR_INTERNAL,
                              "photon: no window swapchain image to render into");
            }
            device->acquired = image.Value();
        }
        backbuffer = device->acquired.texture;
        backbufferView = device->acquired.view;
    }

    // Rebuild the renderer's scene description from the instances.
    photon::Scene& description = scene->scene;
    description.objects.clear();
    description.objects.reserve(scene->instances.size());
    for (const cg_instance_t* instance : scene->instances)
    {
        photon::SceneObject object;
        object.name = "instance";
        object.shape = instance->mesh->shape;
        object.transform = Decompose(instance->transform);
        object.material = instance->material->material;
        object.selection =
            (instance->flags & CG_INSTANCE_FLAG_ACTIVE) != 0u     ? photon::Selection::Active
            : (instance->flags & CG_INSTANCE_FLAG_SELECTED) != 0u ? photon::Selection::Selected
                                                                  : photon::Selection::None;
        description.objects.push_back(object);
    }

    const auto now = std::chrono::steady_clock::now();
    float delta = std::chrono::duration<float>(now - device->lastSubmit).count();
    delta = std::clamp(delta, 1.0f / 240.0f, 0.25f);
    device->lastSubmit = now;
    if (!device->timeFromHost)
    {
        device->sceneTime += delta;
    }

    const cg_view_desc& viewDesc = view->desc;
    const bool cameraMoved =
        !device->hasLastView ||
        std::memcmp(device->lastView, viewDesc.view, sizeof(device->lastView)) != 0 ||
        std::memcmp(device->lastProjection, viewDesc.projection, sizeof(device->lastProjection)) !=
            0;
    std::memcpy(device->lastView, viewDesc.view, sizeof(device->lastView));
    std::memcpy(device->lastProjection, viewDesc.projection, sizeof(device->lastProjection));
    device->hasLastView = true;

    photon::FrameDesc frame;
    frame.scene = &description;
    frame.view = ToViewState(viewDesc);
    frame.time = device->sceneTime;
    frame.deltaTime = delta;
    frame.cameraMoved = cameraMoved;
    frame.sceneAnimated = scene->contentMoved;
    frame.resetHistory = scene->structureChanged;
    frame.settings = device->settings;
    // The controller's resolution: steered by GPU time against the budget, the
    // same whether the camera moves or not (the tier's largest without one).
    frame.screenScale = device->scalability.ScreenScale();
    frame.probeShare = device->scalability.ProbeShare();
    frame.lightingScale = device->scalability.GlossyScale();
    if (device->frameBudgetMs <= 0.0f && cameraMoved && device->navigationScale > 0.0f)
    {
        frame.lightingScale *= device->navigationScale;
    }
    frame.overlay = nullptr;
    frame.debugLines = scene->debugLines.empty() ? nullptr : scene->debugLines.data();
    frame.debugLineCount = static_cast<cg_uint32>(scene->debugLines.size());
    frame.overlayStyle = device->overlayStyle;
    scene->structureChanged = false;
    scene->contentMoved = false;

    rhi::CommandList& list = device->lists[slot];
    if (!list.Begin() || !device->renderer.Record(list, frame, backbuffer, backbufferView, slot))
    {
        return Notify(device, CG_ERROR_INTERNAL, "photon: frame recording failed");
    }

    if (capture)
    {
        // Copy the finished image into this slot's readback buffer.
        const rhi::TextureBarrier toCopy{backbuffer, rhi::SubresourceRange{},
                                         rhi::ResourceState::Present,
                                         rhi::ResourceState::CopySource};
        const rhi::TextureBarrier back{backbuffer, rhi::SubresourceRange{},
                                       rhi::ResourceState::CopySource, rhi::ResourceState::Present};
        rhi::BufferTextureCopy copy{};
        copy.buffer = device->readback[slot];
        copy.bufferRowPitch = device->pitch;
        copy.texture = backbuffer;
        copy.width = device->width;
        copy.height = device->height;
        if (!list.Barrier({}, cyber::memory::Span<const rhi::TextureBarrier>(&toCopy, 1)) ||
            !list.CopyTextureToBuffer(copy) ||
            !list.Barrier({}, cyber::memory::Span<const rhi::TextureBarrier>(&back, 1)))
        {
            return Notify(device, CG_ERROR_INTERNAL, "photon: frame copy recording failed");
        }
    }
    if (!list.End())
    {
        return Notify(device, CG_ERROR_INTERNAL, "photon: frame recording failed");
    }

    const rhi::CommandListHandle handle = list.Handle();
    const rhi::FenceSignal signal{device->fence, device->nextFence};
    rhi::SubmitDesc submit{};
    submit.queue = rhi::QueueKind::Graphics;
    submit.commandLists = cyber::memory::Span<const rhi::CommandListHandle>(&handle, 1);
    submit.signals = cyber::memory::Span<const rhi::FenceSignal>(&signal, 1);
    submit.label = "photon frame";
    if (!device->device.Submit(submit))
    {
        return Notify(device, CG_ERROR_INTERNAL, "photon: submission failed");
    }
    device->slotFence[slot] = device->nextFence++;
    device->slotCaptured[slot] = capture;
    device->lastSlot = static_cast<int>(slot);
    ++device->serial;

    if (presenting)
    {
        // The present is queued behind the frame on the same queue.
        const auto presented = device->swapchain.Present();
        device->acquired = rhi::SwapChainFrame{};
        if (!presented)
        {
            return Notify(device, CG_ERROR_INTERNAL, "photon: presenting to the window failed");
        }
        ++device->framesPresented;
        device->occluded = device->swapchain.Info().occluded;
        if (capture && device->captureRequests > 0)
        {
            --device->captureRequests;
        }
        // Start-to-present time on the host, which display pacing plans for.
        if (device->frameStart >= 0.0)
        {
            const double cpu = (cyber::platform::Clock::NowSeconds() - device->frameStart) * 1000.0;
            PresentPacer& pacer = device->pacer;
            pacer.cpuMilliseconds =
                pacer.cpuMilliseconds > 0.0 ? pacer.cpuMilliseconds * 0.8 + cpu * 0.2 : cpu;
            device->frameStart = -1.0;
        }
    }
    return CG_SUCCESS;
}

namespace
{

// Copies the frame in readback slot `slot` into the host's image, waiting for
// the GPU to finish it first. The caller checked `device` and the slot.
cg_result ReadSlot(cg_device device, u32 slot, cg_image* image) noexcept
{
    if (image->format != CG_PIXEL_FORMAT_RGBA8_SRGB && image->format != CG_PIXEL_FORMAT_BGRA8_SRGB)
    {
        return CG_ERROR_UNSUPPORTED;
    }
    const u64 rowBytes = static_cast<u64>(device->width) * 4;
    const u64 stride = image->row_stride_bytes != 0 ? image->row_stride_bytes : rowBytes;
    image->width = device->width;
    image->height = device->height;
    image->row_stride_bytes = stride;
    image->required_bytes = stride * (device->height - 1) + rowBytes;
    if (stride < rowBytes || image->pixels == nullptr ||
        image->capacity_bytes < image->required_bytes)
    {
        return CG_ERROR_BUFFER_TOO_SMALL;
    }
    if (!device->device.WaitFence(device->fence, device->slotFence[slot]))
    {
        return Notify(device, CG_ERROR_INTERNAL, "photon: waiting for the frame failed");
    }
    if (!device->device.ReadBuffer(
            device->readback[slot], 0,
            cyber::memory::Span<cyber::memory::Byte>(
                reinterpret_cast<cyber::memory::Byte*>(device->staging.data()),
                device->staging.size())))
    {
        return Notify(device, CG_ERROR_INTERNAL, "photon: readback failed");
    }
    auto* out = static_cast<unsigned char*>(image->pixels);
    for (u32 y = 0; y < device->height; ++y)
    {
        const unsigned char* source =
            device->staging.data() + static_cast<usize>(y) * device->pitch;
        unsigned char* row = out + static_cast<usize>(y) * stride;
        if (image->format == CG_PIXEL_FORMAT_BGRA8_SRGB)
        {
            std::memcpy(row, source, static_cast<usize>(rowBytes));
            for (u32 x = 0; x < device->width; ++x)
            {
                row[x * 4 + 3] = 255;
            }
        }
        else
        {
            for (u32 x = 0; x < device->width; ++x)
            {
                row[x * 4 + 0] = source[x * 4 + 2];
                row[x * 4 + 1] = source[x * 4 + 1];
                row[x * 4 + 2] = source[x * 4 + 0];
                row[x * 4 + 3] = 255;
            }
        }
    }
    return CG_SUCCESS;
}

}  // namespace

cg_result CG_CALL CaptureScreenshot(cg_device device, cg_image* image) noexcept
{
    if (device == nullptr || !StructOk(image, sizeof(cg_image)))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    // A presented frame is resident only when the host asked for its capture.
    if (device->lastSlot < 0 || !device->slotCaptured[static_cast<u32>(device->lastSlot)])
    {
        return CG_ERROR_INVALID_STATE;
    }
    return ReadSlot(device, static_cast<u32>(device->lastSlot), image);
}

cg_result CG_CALL CaptureFrame(cg_device device, cg_uint64 frameIndex, cg_image* image) noexcept
{
    if (device == nullptr || !StructOk(image, sizeof(cg_image)))
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    // Frame n (from zero) went to slot n % kFramesInFlight and signals fence
    // value n + 1; the slot still holds it only while no later frame reused
    // it and no resize or quality change dropped it (slotFence reset to 0).
    if (frameIndex >= device->serial || frameIndex + photon::kFramesInFlight < device->serial)
    {
        return CG_ERROR_INVALID_STATE;
    }
    const auto slot = static_cast<u32>(frameIndex % photon::kFramesInFlight);
    if (device->slotFence[slot] != frameIndex + 1 || !device->slotCaptured[slot])
    {
        return CG_ERROR_INVALID_STATE;
    }
    return ReadSlot(device, slot, image);
}

cg_result GetPluginApi(cg_uint32 requestedVersion, cg_plugin_api* api) noexcept
{
    constexpr usize prefix = offsetof(cg_plugin_api, get_info) + sizeof(cg_plugin_api::get_info);
    if (api == nullptr || api->size < prefix)
    {
        return CG_ERROR_INVALID_ARGUMENT;
    }
    if (requestedVersion != CG_ABI_VERSION)
    {
        return CG_ERROR_INCOMPATIBLE_VERSION;
    }
    cg_plugin_api table{};
    table.version = CG_STRUCT_VERSION_1;
    table.abi_version = CG_ABI_VERSION;
    table.get_info = GetInfo;
    table.create_device = CreateDevice;
    table.destroy_device = DestroyDevice;
    table.resize_device = ResizeDevice;
    table.create_scene = CreateScene;
    table.destroy_scene = DestroyScene;
    table.create_view = CreateView;
    table.update_view = UpdateView;
    table.destroy_view = DestroyView;
    table.create_mesh = CreateMesh;
    table.destroy_mesh = DestroyMesh;
    table.create_material = CreateMaterial;
    table.update_material = UpdateMaterial;
    table.destroy_material = DestroyMaterial;
    table.create_instance = CreateInstance;
    table.update_instance = UpdateInstance;
    table.destroy_instance = DestroyInstance;
    table.draw_debug_lines = DrawDebugLines;
    table.submit_frame = SubmitFrame;
    table.capture_screenshot = CaptureScreenshot;
    table.create_shape_mesh = CreateShapeMesh;
    table.create_pbr_material = CreatePbrMaterial;
    table.update_pbr_material = UpdatePbrMaterial;
    table.set_environment = SetEnvironment;
    table.set_render_settings = SetRenderSettings;
    table.get_frame_info = GetFrameInfo;
    table.query_frame_status = QueryFrameStatus;
    table.capture_frame = CaptureFrame;
    table.set_present_target = SetPresentTarget;
    table.wait_for_next_frame = WaitForNextFrame;
    table.request_frame_capture = RequestFrameCapture;

    const cg_uint32 capacity = api->size;
    const auto tableSize = static_cast<cg_uint32>(sizeof(table));
    const cg_uint32 written = capacity < tableSize ? capacity : tableSize;
    table.size = written;
    std::memcpy(api, &table, written);
    return CG_SUCCESS;
}

}  // namespace

CG_PLUGIN_EXPORT cg_result CG_CALL cgGetPluginApi(cg_uint32 requested_abi_version,
                                                  cg_plugin_api* in_out_api)
{
    return GetPluginApi(requested_abi_version, in_out_api);
}
