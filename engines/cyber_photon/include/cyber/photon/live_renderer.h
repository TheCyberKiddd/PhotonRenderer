#pragma once

// Photon's real-time renderer on the RHI.
//
// Lighting is computed for the current scene each frame (ADR 0034). Diffuse
// GI persists in world-space probes; temporal history is used for screen-space
// anti-aliasing and upscaling (ADR 0039). Frame graph (all compute except the
// last pass):
//
//   probes      world space, while the scene or lighting changes: a share of
//               the probes traces rays and folds them into octahedral maps
//               (dynamic diffuse global illumination)
//   visibility  render resolution: a primary ray through every pixel (jittered
//               when TSR is on), tile culling, filtered materials -> G-buffer
//   light vis   render resolution: the sun's analytic soft visibility and
//               analytic contact occlusion
//   reflect     render resolution: traced mirror and glass reflections
//   glossy      glossy resolution: one ray along each lobe's dominant
//               direction, then an edge-aware blur as wide as the lobe
//   shade       render resolution: probes x occlusion, sun x visibility,
//               specular, emission, sky, fog -> HDR image; edge pixels listed
//   tsr         screen resolution: jittered frames reconstructed into a
//               temporal history (ADR 0039); or, with temporal upscaling
//               off, edges: per edge pixel 4, 8 or 16 sub-pixel geometry
//               rays resolve the true coverage inside the frame
//   bloom       1/8 resolution, auto exposure
//   present     scale to the screen, tone mapping, grading, overlay
//
// The render resolution can change every frame (dynamic resolution and
// supersampling: FrameDesc::screenScale): render-resolution buffers are
// allocated for the largest scale the quality settings allow and passes use a
// part of them, so a change costs nothing and never stalls the GPU.
//
// The renderer reads a `cyber::photon::Scene` every frame and never modifies it.

#include <cyber/photon/math.h>
#include <cyber/photon/scene.h>
#include <cyber/photon/sky.h>
#include <cyber/rhi/command_list.h>
#include <cyber/rhi/device.h>
#include <cyber/rhi/handle.h>

#include <array>
#include <cstdint>
#include <vector>

namespace cyber::photon
{

struct ViewState
{
    Vec3 position{};
    Vec3 right{1.0f, 0.0f, 0.0f};
    Vec3 up{0.0f, 1.0f, 0.0f};
    Vec3 forward{0.0f, 0.0f, -1.0f};
    float tanHalfFovX = 1.0f;
    float tanHalfFovY = 1.0f;
};

enum class DebugView : std::uint32_t
{
    Lit = 1,
    Albedo = 2,
    Normals = 3,
    Raw = 4,  // lighting only: every surface white and diffuse
};

struct RenderSettings
{
    // Light bounces the probes gather: 1 = light arriving straight from the
    // sun, sky and emitters; 2 or more = multi-bounce indirect light.
    std::uint32_t maxBounces = 2;
    bool fog = true;  // exponential height fog (on by default, as in Unreal's default level)
    bool depthOfField = false;  // reserved: not part of the real-time frame
    float apertureRadius = 0.035f;
    float focusDistance = 6.0f;
    DebugView view = DebugView::Lit;
    float exposureEv = 0.0f;
    float bloom = 0.06f;
    float sharpen = 0.5f;  // reserved
    float vignette = 0.22f;
    // A clear day: light near the camera, the horizon still hazed, so the
    // ground plane fades into the sky instead of ending in a hard line.
    float fogDensity = 0.0025f;
    std::uint32_t denoisePasses = 3;  // glossy reflection filter passes (2..4)
    float detailBias = 1.0f;          // > 1 filters procedural detail earlier
    // Temporal super resolution (ADR 0039): jittered frames reconstructed into
    // a screen-resolution history, as Unreal's TSR. Off: every frame stands
    // alone and silhouettes get per-edge supersampling instead (ADR 0034).
    bool temporalUpscaling = true;
};

// What the frame spends its GPU time on. The scalability controller
// (scalability.h) picks these from the GPU's measured speed; hosts may also
// set them directly.
struct QualitySettings
{
    std::uint32_t edgeSamples = 8;  // sub-pixel geometry rays per edge pixel: 4, 8 or 16
    float maxScreenScale = 1.0f;    // largest render resolution (1 = screen; up to 2 supersamples)
    float probeSpacing = 1.0f;      // metres between probes (widened to fit the probe limit)
    std::uint32_t probeRays = 64;   // rays per probe update (32..256)
    std::uint32_t probeRaysPerFrame = 65536;  // probe rays per frame while the light changes
    float materialFootprint = 1.5f;           // procedural detail is filtered to this many pixels
};

// Statistics overlay text: up to kOverlayLines lines of kOverlayChars ASCII
// characters, each line with its own colour.
inline constexpr std::uint32_t kOverlayLines = 10;
inline constexpr std::uint32_t kOverlayChars = 96;
inline constexpr std::uint32_t kOverlayLineWords = 1 + kOverlayChars / 4;

struct OverlayText
{
    std::uint32_t words[kOverlayLines * kOverlayLineWords]{};
    std::uint32_t lines = 0;
    std::uint32_t widest = 0;

    void Clear() noexcept;
    // Appends a line in colour 0xRRGGBB; longer text is cut.
    void Add(std::uint32_t rgb, const char* text) noexcept;
};

// A world-space line drawn over the image (ADR 0042), depth-tested against
// the scene. The colour is a display (sRGB) value with opacity.
struct DebugLine
{
    Vec3 start{};
    Vec3 end{};
    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
};

inline constexpr std::uint32_t kMaxDebugLines = 32768;

// How selection outlines and debug lines look (ADR 0042). Colours are
// display (sRGB) values.
struct OverlayStyle
{
    // Electric cyan: reads against warm and cool scenes alike and is Cyber's
    // own, not Blender's orange.
    Vec3 selectedColor{0.0f, 0.60f, 1.0f};
    Vec3 activeColor{0.36f, 0.94f, 1.0f};
    float outlineWidthPixels = 2.0f;
    float hiddenLineOpacity = 0.3f;
    float lineWidthPixels = 1.0f;
};

struct FrameDesc
{
    const Scene* scene = nullptr;
    ViewState view{};
    float time = 0.0f;
    float deltaTime = 1.0f / 60.0f;
    bool cameraMoved = false;
    bool sceneAnimated = false;  // objects or the sun moved: the probes refresh
    bool resetHistory = false;   // the scene changed structurally: the probes start over
    RenderSettings settings{};
    // Glossy reflection resolution as a fraction of the render resolution,
    // clamped to the renderer's maximum scale.
    float lightingScale = 0.5f;
    // Render resolution for this frame as a fraction of the screen, clamped to
    // [0.4, QualitySettings::maxScreenScale]; 0 keeps ScreenScale(). Free to
    // change every frame.
    float screenScale = 0.0f;
    // Share of QualitySettings::probeRaysPerFrame this frame may trace while
    // the probes update, (0, 1]: a GPU that cannot afford the tier's probe
    // budget spreads the same updates over more frames (the light then takes
    // longer to follow a change) instead of missing its frame time.
    float probeShare = 1.0f;
    const OverlayText* overlay = nullptr;  // nullptr: no overlay
    // Debug lines for this frame (at most kMaxDebugLines are drawn).
    const DebugLine* debugLines = nullptr;
    std::uint32_t debugLineCount = 0;
    OverlayStyle overlayStyle{};
};

// Seconds a still view takes to stop changing at all once the light is
// still: the probes have converged and stop updating, and the exposure has
// adapted. Hosts may stop rendering a settled view (LiveRenderer::Settled).
inline constexpr float kSettleSeconds = 2.0f;
// Still frames that count as settled at the least (very high frame rates).
inline constexpr std::uint32_t kSettledFrames = 16;

// Frames the CPU may record ahead of the GPU. Per-frame CPU-written resources
// (staging memory, timestamp queries) are duplicated this many times.
inline constexpr std::uint32_t kFramesInFlight = 2;

// The most irradiance probes a volume holds (64 x 64 x 64 at most per axis).
inline constexpr std::uint32_t kMaxProbes = 4096;

// Per-dispatch GPU timing (Unreal's "stat gpu"): with pass profiling on, every
// dispatch of a frame is bracketed by timestamps and reported under its label.
inline constexpr std::uint32_t kMaxProfiledPasses = 48;

struct PassTiming
{
    const char* label = "";  // static string: the dispatch's label
    double milliseconds = 0.0;
};

struct PassTimings
{
    bool valid = false;
    std::uint32_t count = 0;
    std::array<PassTiming, kMaxProfiledPasses> passes{};
};

// GPU time per stage in milliseconds, from timestamp queries.
struct GpuTimings
{
    bool valid = false;
    double probes = 0.0;      // upload and probe updates (part of `lighting`)
    double visibility = 0.0;  // visibility and materials, sun visibility, traced reflections
    double lighting = 0.0;    // probe updates, glossy reflections, shading
    double denoise = 0.0;     // temporal upscaling or edge AA (legacy field name)
    double bloom = 0.0;       // bloom + exposure
    double resolve = 0.0;     // legacy separate resolve stage; current TSR is included in `denoise`
    double present = 0.0;
    double total = 0.0;
    // The pixel counts the frame was rendered with, for the cost model.
    double nativePixels = 0.0;    // render resolution
    double lightingPixels = 0.0;  // glossy resolution
    double probeRays = 0.0;       // probe rays traced
};

class LiveRenderer
{
public:
    LiveRenderer() = default;
    LiveRenderer(const LiveRenderer&) = delete;
    LiveRenderer& operator=(const LiveRenderer&) = delete;
    ~LiveRenderer();

    // `width` and `height` are the output (swapchain) size. Glossy reflection
    // buffers are sized for `maxScale` times the largest render resolution.
    // `screenScale` is the default render resolution as a fraction of the
    // screen. `pipelineCachePath` (UTF-8, optional) names a file that keeps
    // the compiled pipelines between runs; a missing, stale, or foreign file is
    // ignored and rewritten.
    bool Create(cyber::rhi::Device& device, std::uint32_t width, std::uint32_t height,
                float maxScale, float screenScale = 1.0f, const char* pipelineCachePath = nullptr);
    // The swapchain size changed.
    bool Resize(std::uint32_t width, std::uint32_t height);
    bool SetScreenScale(float screenScale);
    [[nodiscard]] float ScreenScale() const noexcept
    {
        return m_screenScale;
    }
    // Changes the largest glossy scale (reallocates the glossy buffers).
    bool SetMaxScale(float maxScale);
    [[nodiscard]] float MaxScale() const noexcept
    {
        return m_maxScale;
    }
    // What the frame spends its time on. A change of maxScreenScale or of the
    // probe ray budget reallocates buffers (after waiting for the GPU); the
    // other settings apply from the next frame.
    bool SetQuality(const QualitySettings& quality);
    [[nodiscard]] const QualitySettings& Quality() const noexcept
    {
        return m_quality;
    }
    // The glossy scale of the last recorded frame.
    [[nodiscard]] float RenderScale() const noexcept
    {
        return m_scale;
    }
    // Glossy reflection resolution of the last recorded frame.
    [[nodiscard]] std::uint32_t RenderWidth() const noexcept
    {
        return m_width;
    }
    [[nodiscard]] std::uint32_t RenderHeight() const noexcept
    {
        return m_height;
    }
    // Render resolution of the last recorded frame.
    [[nodiscard]] std::uint32_t OutputWidth() const noexcept
    {
        return m_outWidth;
    }
    [[nodiscard]] std::uint32_t OutputHeight() const noexcept
    {
        return m_outHeight;
    }
    [[nodiscard]] std::uint32_t ScreenWidth() const noexcept
    {
        return m_screenWidth;
    }
    [[nodiscard]] std::uint32_t ScreenHeight() const noexcept
    {
        return m_screenHeight;
    }
    // Probes in the current volume (0 before the first frame or without
    // bounded objects).
    [[nodiscard]] std::uint32_t ProbeCount() const noexcept
    {
        return m_probeTotal;
    }
    void Destroy();

    // Records the whole frame into `list`, ending with the swapchain image in
    // the Present state. `slot` (0..kFramesInFlight-1) picks the per-frame
    // resources; the caller must have waited for the GPU to finish the last
    // frame recorded with the same slot.
    bool Record(cyber::rhi::CommandList& list, const FrameDesc& frame,
                cyber::rhi::TextureHandle backbuffer, cyber::rhi::TextureViewHandle backbufferView,
                std::uint32_t slot);

    // Reads the stage timings of the frame last recorded with `slot`, once
    // `fence` has reached `value` (the signal of that frame's submission).
    GpuTimings ReadTimings(std::uint32_t slot, cyber::rhi::FenceHandle fence, std::uint64_t value);

    // Pass profiling: off by default (one timestamp per dispatch). Takes
    // effect from the next recorded frame.
    void SetPassProfiling(bool enabled) noexcept
    {
        m_passProfiling = enabled;
    }
    [[nodiscard]] bool PassProfiling() const noexcept
    {
        return m_passProfiling;
    }
    // The per-dispatch GPU times of the frame last recorded with `slot`, once
    // `fence` has reached `value`. Invalid unless that frame was profiled.
    PassTimings ReadPassTimings(std::uint32_t slot, cyber::rhi::FenceHandle fence,
                                std::uint64_t value);

    // Frames rendered since the view or the scene last changed.
    [[nodiscard]] std::uint32_t StillFrames() const noexcept
    {
        return m_stillFrames;
    }
    // True once a still view no longer changes: the light has been still long
    // enough for the probes to converge and stop, and for the exposure to adapt.
    [[nodiscard]] bool Settled() const noexcept
    {
        return m_stillFrames >= kSettledFrames && m_stillSeconds >= kSettleSeconds &&
               m_probesFrozen;
    }
    // Frames since the light last changed (the probes refresh until it has
    // been still for kSettleSeconds).
    [[nodiscard]] std::uint32_t HistoryFrames() const noexcept
    {
        return m_lightStillFrames;
    }

private:
    struct Pass
    {
        cyber::rhi::ShaderHandle shader;
        cyber::rhi::BindGroupLayoutHandle groupLayout;
        cyber::rhi::PipelineLayoutHandle pipelineLayout;
        cyber::rhi::PipelineHandle pipeline;
    };

    struct TrackedBuffer
    {
        cyber::rhi::BufferHandle handle;
        cyber::rhi::ResourceState state = cyber::rhi::ResourceState::Undefined;
    };

    struct TrackedTexture
    {
        cyber::rhi::TextureHandle handle;
        cyber::rhi::TextureViewHandle view;
        cyber::rhi::ResourceState state = cyber::rhi::ResourceState::Undefined;
    };

    // One binding of a bind group: a buffer, a texture or a sampler.
    struct Bind
    {
        TrackedBuffer* buffer = nullptr;
        TrackedTexture* texture = nullptr;
        bool sampler = false;
        bool wrap = false;  // the wrapping sampler instead of the clamping one
    };

    // One resource a dispatch touches and how.
    struct Access
    {
        TrackedBuffer* buffer = nullptr;
        TrackedTexture* texture = nullptr;
        bool write = false;
        bool indirect = false;  // read as indirect dispatch arguments
    };

    // Where the probe grid sits: recomputed when the scene's bounds outgrow it.
    struct ProbeGrid
    {
        Vec3 origin{};
        Vec3 spacing{1.0f, 1.0f, 1.0f};
        std::uint32_t counts[3] = {0, 0, 0};
    };

    bool CreatePipelines();
    bool CreateRenderResources();
    bool CreateGlossyResources();
    bool CreateProbeResources();
    void DestroyRenderResources();
    void DestroyGlossyResources();
    void DestroyProbeResources();
    void DestroyBindGroups();
    bool CreateBindGroups();
    bool CreateComputePass(Pass& pass, const unsigned char* code, std::size_t size,
                           const cyber::rhi::BindGroupLayoutEntry* entries, std::uint32_t count,
                           bool pushConstants, const char* label);
    bool MakeBuffer(TrackedBuffer& out, std::uint64_t bytes, std::uint32_t stride,
                    cyber::rhi::BufferUsage usage, const char* label);
    bool MakeTexture(TrackedTexture& out, std::uint32_t width, std::uint32_t height,
                     const char* label,
                     cyber::rhi::Format format = cyber::rhi::Format::RGBA16Float);
    bool MakeGroup(cyber::rhi::BindGroupHandle& out, cyber::rhi::BindGroupLayoutHandle layout,
                   const cyber::rhi::BindGroupLayoutEntry* entries,
                   std::initializer_list<Bind> binds);
    bool Transition(cyber::rhi::CommandList& list, TrackedBuffer& buffer,
                    cyber::rhi::ResourceState to);
    bool Transition(cyber::rhi::CommandList& list, TrackedTexture& texture,
                    cyber::rhi::ResourceState to);
    bool Prepare(cyber::rhi::CommandList& list, const Pass& pass, cyber::rhi::BindGroupHandle group,
                 std::initializer_list<Access> access, const void* push, std::uint32_t pushBytes,
                 const char* label);
    bool Dispatch(cyber::rhi::CommandList& list, const Pass& pass,
                  cyber::rhi::BindGroupHandle group, std::initializer_list<Access> access,
                  std::uint32_t x, std::uint32_t y, const void* push, std::uint32_t pushBytes,
                  const char* label);
    bool DispatchIndirect(cyber::rhi::CommandList& list, const Pass& pass,
                          cyber::rhi::BindGroupHandle group, std::initializer_list<Access> access,
                          TrackedBuffer& arguments, const char* label);
    bool UploadFrame(cyber::rhi::CommandList& list, const FrameDesc& frame);
    bool UploadStatic();
    bool UpdateProbeGrid(const Scene& scene, bool& changed);
    bool RecordProbes(cyber::rhi::CommandList& list, std::uint32_t first, std::uint32_t count,
                      std::uint32_t seed, float keep);
    void Stamp(cyber::rhi::CommandList& list, std::uint32_t marker);
    // Starts the profiled pass `label` (pass profiling only); the next mark or
    // the end of the frame ends it.
    void MarkPass(cyber::rhi::CommandList& list, const char* label);
    void EndPassProfile(cyber::rhi::CommandList& list);
    void UpdateSizes(float screenScale, float glossyScale) noexcept;
    [[nodiscard]] std::uint32_t MaxRenderWidth() const noexcept;
    [[nodiscard]] std::uint32_t MaxRenderHeight() const noexcept;
    [[nodiscard]] std::uint32_t EdgeCapacity() const noexcept;
    [[nodiscard]] std::uint32_t ProbeRayCapacity() const noexcept;
    void OpenPipelineCache(const char* path);
    void SavePipelineCache(const char* path);

    cyber::rhi::Device* m_device = nullptr;
    std::uint32_t m_width = 0;  // glossy resolution of the current frame
    std::uint32_t m_height = 0;
    std::uint32_t m_outWidth = 0;  // render resolution of the current frame
    std::uint32_t m_outHeight = 0;
    std::uint32_t m_screenWidth = 0;  // swapchain resolution
    std::uint32_t m_screenHeight = 0;
    float m_screenScale = 1.0f;
    float m_scale = 0.5f;     // glossy scale of the current frame
    float m_maxScale = 1.0f;  // largest glossy scale
    QualitySettings m_quality{};
    float m_allocatedScreenScale = 1.0f;     // maxScreenScale the render buffers hold
    std::uint32_t m_allocatedProbeRays = 0;  // probe ray buffer capacity

    Pass m_probeTrace{};
    std::array<Pass, 2> m_probeBlend{};  // irradiance, distance
    Pass m_gbuffer{};
    Pass m_lightVis{};
    Pass m_reflect{};
    Pass m_glossy{};
    Pass m_glossyFilter{};
    Pass m_shade{};
    Pass m_tsr{};
    Pass m_edgeArgs{};
    Pass m_edgeAa{};
    Pass m_edgeResolve{};
    Pass m_linesClear{};  // debug lines (ADR 0042)
    Pass m_linesDraw{};
    Pass m_selectionPass{};         // the screen-resolution selection mask
    std::array<Pass, 4> m_bloom{};  // downsample, exposure, blur h, blur v
    cyber::rhi::ShaderHandle m_presentVs;
    cyber::rhi::ShaderHandle m_presentPs;
    cyber::rhi::BindGroupLayoutHandle m_presentGroupLayout;
    cyber::rhi::PipelineLayoutHandle m_presentPipelineLayout;
    cyber::rhi::PipelineHandle m_presentPipeline;
    cyber::rhi::BufferHandle m_fullscreenTriangle;
    cyber::rhi::SamplerHandle m_linearClamp;
    cyber::rhi::SamplerHandle m_linearWrap;
    TrackedTexture m_noise{};  // 3D value noise for the procedural materials

    // Persistent buffers.
    std::array<TrackedBuffer, kFramesInFlight> m_staging{};  // one per frame in flight
    std::uint32_t m_slot = 0;
    cyber::rhi::TimestampQueryHeapHandle m_timestamps;
    cyber::rhi::PipelineCacheHandle m_pipelineCache;
    double m_timestampPeriodMs = 0.0;
    bool m_passProfiling = false;
    std::array<std::uint32_t, kFramesInFlight> m_passCount{};
    std::array<std::array<const char*, kMaxProfiledPasses>, kFramesInFlight> m_passLabels{};
    std::array<double, kFramesInFlight> m_slotNativePixels{};
    std::array<double, kFramesInFlight> m_slotLightingPixels{};
    std::array<double, kFramesInFlight> m_slotProbeRays{};
    TrackedBuffer m_constants{};
    TrackedBuffer m_objects{};
    TrackedBuffer m_lights{};
    TrackedBuffer m_sky{};
    TrackedBuffer m_exposure{};
    TrackedBuffer m_nodes{};
    TrackedBuffer m_overlay{};
    TrackedBuffer m_font{};

    // Irradiance probes (world space).
    TrackedBuffer m_probeRays{};
    TrackedBuffer m_probeStates{};
    TrackedBuffer m_probeIrradianceHistory{};
    TrackedBuffer m_probeDistanceHistory{};
    TrackedTexture m_probeIrradiance{};
    TrackedTexture m_probeDistance{};

    // Render resolution (allocated for the largest render scale).
    TrackedBuffer m_gNative{};
    TrackedBuffer m_lightVisibility{};
    TrackedBuffer m_refl{};
    TrackedTexture m_hdr{};
    TrackedBuffer m_edgeList{};
    TrackedBuffer m_edgeOut{};
    TrackedBuffer m_edgeCounter{};
    TrackedBuffer m_edgeArgsBuffer{};
    TrackedBuffer
        m_selection{};  // screen pixels: selected and active coverage (ADR 0042, selection.hlsl)
    TrackedBuffer m_lineTarget{};  // screen pixels: the nearest debug line over each
    TrackedBuffer m_debugLines{};  // the frame's lines (GpuLine)
    TrackedBuffer m_bloomA{};
    TrackedBuffer m_bloomB{};
    TrackedTexture m_bloomTex{};
    std::array<TrackedTexture, 2> m_history{};  // temporal history, screen resolution, ping-pong
    bool m_historyValid = false;

    // Glossy resolution.
    std::array<TrackedBuffer, 2> m_glossyBuffers{};

    cyber::rhi::BindGroupHandle m_probeTraceGroup{};
    std::array<cyber::rhi::BindGroupHandle, 2> m_probeBlendGroups{};
    cyber::rhi::BindGroupHandle m_gbufferGroup{};
    cyber::rhi::BindGroupHandle m_lightVisGroup{};
    cyber::rhi::BindGroupHandle m_reflectGroup{};
    cyber::rhi::BindGroupHandle m_glossyGroup{};
    std::array<cyber::rhi::BindGroupHandle, 2> m_glossyFilterGroups{};  // [0]: A -> B, [1]: B -> A
    std::array<cyber::rhi::BindGroupHandle, 2> m_shadeGroups{};         // glossy result in A or B
    cyber::rhi::BindGroupHandle m_edgeArgsGroup{};
    cyber::rhi::BindGroupHandle m_edgeAaGroup{};
    cyber::rhi::BindGroupHandle m_edgeResolveGroup{};
    cyber::rhi::BindGroupHandle m_linesClearGroup{};
    cyber::rhi::BindGroupHandle m_linesDrawGroup{};
    cyber::rhi::BindGroupHandle m_selectionGroup{};
    bool m_anySelected = false;     // the frame being recorded has a selection to outline
    std::uint32_t m_lineCount = 0;  // lines uploaded for the frame being recorded
    cyber::rhi::BindGroupHandle m_bloomDownGroup{};
    std::array<cyber::rhi::BindGroupHandle, 3> m_bloomGroups{};  // exposure, blur h, blur v
    cyber::rhi::BindGroupHandle m_presentGroup{};
    std::array<cyber::rhi::BindGroupHandle, 2> m_tsrGroups{};  // read history i, write the other
    std::array<cyber::rhi::BindGroupHandle, 2>
        m_presentTsrGroups{};  // present what m_tsrGroups[i] wrote

    // Frame state.
    std::uint64_t m_frameIndex = 0;
    std::uint32_t m_stillFrames = 0;
    float m_stillSeconds = 0.0f;
    std::uint32_t m_lightStillFrames = 0;
    float m_lightStillSeconds = 0.0f;
    bool m_probesFrozen = false;
    bool m_probesNeedReset = true;
    std::uint32_t m_probeCursor = 0;
    std::uint32_t m_probeSeed = 1;
    std::uint32_t m_probeTotal = 0;
    ProbeGrid m_probeGrid{};
    float m_smoothDelta = 1.0f / 60.0f;  // smoothed frame interval
    bool m_resetPending = true;
    bool m_staticUploaded = false;
    ViewState m_previousView{};
    std::vector<Affine> m_previousTransforms;
    SkyResult m_sky_{};
    float m_ambientSh[9][4]{};
    bool m_skyValid = false;
    Sun m_skySun{};
    std::uint32_t m_lightCount = 0;
    std::uint32_t m_unboundedCount = 0;
    std::uint32_t m_nodeCount = 0;
};

}  // namespace cyber::photon
