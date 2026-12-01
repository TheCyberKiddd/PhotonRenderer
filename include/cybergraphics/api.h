#ifndef CYBERGRAPHICS_API_H
#define CYBERGRAPHICS_API_H

#include <stdint.h>

#if defined(_WIN32)
#define CG_CALL __cdecl
#if defined(CG_PLUGIN_BUILD)
#define CG_PLUGIN_EXPORT __declspec(dllexport)
#else
#define CG_PLUGIN_EXPORT
#endif
#else
#define CG_CALL
#if defined(CG_PLUGIN_BUILD) && (defined(__GNUC__) || defined(__clang__))
#define CG_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define CG_PLUGIN_EXPORT
#endif
#endif

#ifdef __cplusplus
extern "C"
{
#endif

typedef int32_t cg_result;
typedef uint32_t cg_uint32;
typedef uint64_t cg_uint64;

#define CG_SUCCESS ((cg_result)0)
#define CG_ERROR_INVALID_ARGUMENT ((cg_result)1)
#define CG_ERROR_INCOMPATIBLE_VERSION ((cg_result)2)
#define CG_ERROR_UNSUPPORTED ((cg_result)3)
#define CG_ERROR_OUT_OF_MEMORY ((cg_result)4)
#define CG_ERROR_BUFFER_TOO_SMALL ((cg_result)5)
#define CG_ERROR_INVALID_STATE ((cg_result)6)
#define CG_ERROR_NOT_FOUND ((cg_result)7)
#define CG_ERROR_LIMIT_EXCEEDED ((cg_result)8)
#define CG_ERROR_INTERNAL ((cg_result)9)
#define CG_ERROR_OUT_OF_RANGE ((cg_result)10)
// Appended: a bounded wait ran out of time (wait_for_next_frame).
#define CG_ERROR_TIMEOUT ((cg_result)11)

#define CG_ABI_VERSION 1U
#define CG_STRUCT_VERSION_1 1U
#define CG_PLUGIN_ENTRY_POINT "cgGetPluginApi"

#define CG_CAPABILITY_SCENE_RENDERING (UINT64_C(1) << 0)
#define CG_CAPABILITY_DEBUG_LINES (UINT64_C(1) << 1)
#define CG_CAPABILITY_SCREENSHOT (UINT64_C(1) << 2)
#define CG_CAPABILITY_RESIZE (UINT64_C(1) << 3)
#define CG_CAPABILITY_LIGHTING (UINT64_C(1) << 4)
// Metallic-roughness materials through create_pbr_material / update_pbr_material.
#define CG_CAPABILITY_PBR_MATERIALS (UINT64_C(1) << 5)
// Analytic primitives through create_shape_mesh.
#define CG_CAPABILITY_ANALYTIC_SHAPES (UINT64_C(1) << 6)
// Sun and sky through set_environment.
#define CG_CAPABILITY_ENVIRONMENT (UINT64_C(1) << 7)
// Devices may be created without a native window; frames are read back with
// capture_screenshot.
#define CG_CAPABILITY_HEADLESS (UINT64_C(1) << 8)
// Images refine over successive frames of an unchanged scene; get_frame_info
// and set_render_settings are available.
#define CG_CAPABILITY_PROGRESSIVE (UINT64_C(1) << 9)
// query_frame_status reports, without waiting, whether submitted frames have
// finished on the GPU, so a host can read back only when capture_screenshot
// will not block.
#define CG_CAPABILITY_FRAME_STATUS (UINT64_C(1) << 10)
// capture_frame reads back a specific recent frame (one of the last two
// submitted), so a host can keep two frames in flight: submit frame n + 1, then
// read frame n while the GPU renders n + 1.
#define CG_CAPABILITY_FRAME_CAPTURE (UINT64_C(1) << 11)
// The device can present to a native window: set_present_target attaches a
// window swapchain to a device created headless, wait_for_next_frame paces the
// host's render thread, and request_frame_capture opts presented frames into
// read-back.
#define CG_CAPABILITY_PRESENT (UINT64_C(1) << 12)
// Appended (ADR 0042): cg_instance_desc::flags marks selected and active
// instances, which the renderer outlines on screen (an editor's selection
// highlight), and cg_render_settings carries the outline and debug line
// style. The outline never changes lighting or accumulation.
#define CG_CAPABILITY_SELECTION_OUTLINE (UINT64_C(1) << 13)

typedef struct cg_device_t* cg_device;
typedef struct cg_scene_t* cg_scene;
typedef struct cg_view_t* cg_view;
typedef struct cg_mesh_t* cg_mesh;
typedef struct cg_material_t* cg_material;
typedef struct cg_instance_t* cg_instance;
typedef struct cg_light_t* cg_light;

typedef void(CG_CALL* cg_error_callback)(void* user_data, cg_result result, const char* message);

typedef struct cg_device_desc
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint32 width;
    cg_uint32 height;
    cg_error_callback error_callback;
    void* error_user_data;
    // Optional borrowed native window required by presentation-capable renderers.
    // Windows plugins interpret this as HWND; null is valid for headless plugins.
    const void* native_window;
} cg_device_desc;

typedef struct cg_scene_desc
{
    cg_uint32 size;
    cg_uint32 version;
} cg_scene_desc;

typedef struct cg_view_desc
{
    cg_uint32 size;
    cg_uint32 version;
    float view[16];
    float projection[16];
    float viewport[4];
    float clear_color[4];
} cg_view_desc;

typedef struct cg_vertex
{
    cg_uint32 size;
    cg_uint32 version;
    float position[3];
    float color[4];
} cg_vertex;

typedef struct cg_mesh_desc
{
    cg_uint32 size;
    cg_uint32 version;
    const cg_vertex* vertices;
    cg_uint32 vertex_count;
    const cg_uint32* indices;
    cg_uint32 index_count;
} cg_mesh_desc;

typedef struct cg_material_desc
{
    cg_uint32 size;
    cg_uint32 version;
    float base_color[4];
} cg_material_desc;

typedef struct cg_instance_desc
{
    cg_uint32 size;
    cg_uint32 version;
    cg_mesh mesh;
    cg_material material;
    float transform[16];
    // Appended (CG_CAPABILITY_SELECTION_OUTLINE): read only when `size`
    // covers it. CG_INSTANCE_FLAG_*.
    cg_uint32 flags;
    cg_uint32 reserved;
} cg_instance_desc;

// cg_instance_desc::flags. ACTIVE implies SELECTED; it gets the brighter
// outline (the object an editor's tools act on).
#define CG_INSTANCE_FLAG_SELECTED 1U
#define CG_INSTANCE_FLAG_ACTIVE 2U

#define CG_LIGHT_DIRECTIONAL 0U
#define CG_LIGHT_POINT 1U
#define CG_LIGHT_SPOT 2U

typedef struct cg_light_desc
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint32 type;
    float position[3];
    float direction[3];
    float color[3];
    float intensity;
    float range;
    float inner_cone_radians;
    float outer_cone_radians;
} cg_light_desc;

typedef struct cg_debug_line
{
    cg_uint32 size;
    cg_uint32 version;
    float start[3];
    float end[3];
    float color[4];
} cg_debug_line;

#define CG_PIXEL_FORMAT_RGBA8_SRGB 1U
#define CG_PIXEL_FORMAT_RGBA32F_LINEAR 2U
// Appended: four bytes per pixel in memory order blue, green, red, alpha,
// sRGB-encoded (the layout of 0xAARRGGBB words on little-endian machines).
#define CG_PIXEL_FORMAT_BGRA8_SRGB 3U

typedef struct cg_image
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint32 format;
    cg_uint32 width;
    cg_uint32 height;
    cg_uint64 row_stride_bytes;
    cg_uint64 capacity_bytes;
    cg_uint64 required_bytes;
    void* pixels;
} cg_image;

// ---- Additions to ABI version 1 (appended; gated by capabilities) ---------

// Analytic primitives, defined in local space and placed by the instance
// transform. Y is up in local space.
#define CG_SHAPE_SPHERE 0U    // unit sphere
#define CG_SHAPE_BOX 1U       // [-1, 1]^3: scale is the half extent
#define CG_SHAPE_PLANE 2U     // local y = 0, infinite, normal +y
#define CG_SHAPE_CYLINDER 3U  // radius 1 around local y, y in [-1, 1], capped

typedef struct cg_shape_desc
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint32 shape;
} cg_shape_desc;

// Procedural surface detail evaluated in world space by renderers that support it.
#define CG_PATTERN_NONE 0U
#define CG_PATTERN_TILES 1U
#define CG_PATTERN_PLASTER 2U
#define CG_PATTERN_MARBLE 3U
#define CG_PATTERN_WATER 4U
#define CG_PATTERN_WOOD 5U
#define CG_PATTERN_BRUSHED 6U
// Appended: a world-aligned level-design grid (pattern_color is the line
// colour, pattern_scale the cell size in metres).
#define CG_PATTERN_GRID 7U

// Metallic-roughness PBR. Colours are linear; emission is radiance.
typedef struct cg_pbr_material_desc
{
    cg_uint32 size;
    cg_uint32 version;
    float base_color[3];
    float roughness;
    float metallic;
    float emission[3];
    float transmission;  // 1 = smooth glass or liquid
    float ior;
    float specular;     // scales the dielectric F0; > 1 gives a clear-coat look
    cg_uint32 pattern;  // CG_PATTERN_*
    float pattern_scale;
    float pattern_color[3];
} cg_pbr_material_desc;

typedef struct cg_environment_desc
{
    cg_uint32 size;
    cg_uint32 version;
    float sun_direction[3];  // unit vector from the scene towards the sun, world space
    float sun_intensity;     // irradiance at the top of the atmosphere
    float sun_angular_radius_radians;
} cg_environment_desc;

#define CG_QUALITY_LOW 0U
#define CG_QUALITY_MEDIUM 1U
#define CG_QUALITY_HIGH 2U
#define CG_QUALITY_EPIC 3U
#define CG_QUALITY_CINEMATIC 4U
// Appended (ADR 0036): the renderer chooses the tier (Low .. Cinematic) from
// the GPU's measured speed against `frame_budget_ms` (60 fps when 0), keeps the
// choice per adapter between runs, and reports it in
// cg_frame_info::quality_tier. Renderers without automatic scalability reject
// it with CG_ERROR_INVALID_ARGUMENT; hosts then fall back to a fixed tier.
#define CG_QUALITY_AUTO 5U

typedef struct cg_render_settings
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint32 quality;      // CG_QUALITY_*
    cg_uint32 max_bounces;  // 0 = the quality preset's value
    float exposure_ev;
    float time_seconds;  // scene time for animated materials (water)
    // Appended: read only when `size` covers it. The lighting resolution, as a
    // fraction of the preset's, for frames whose camera moved; 0 keeps the
    // preset's. Native-resolution visibility, materials, and anti-aliasing are
    // unaffected, and the first still frame returns to full lighting.
    float navigation_lighting_scale;
    // Appended: read only when `size` covers it. GPU frame-time budget in
    // milliseconds for dynamic resolution (r.DynamicRes.FrameTimeBudget in
    // Unreal terms): the renderer steers its render and lighting resolution
    // every frame to stay within it (down to 50% screen percentage for a fixed
    // tier) and scales the image to the output. 0 renders every frame at the
    // tier's full resolution.
    float frame_budget_ms;
    // Appended (CG_CAPABILITY_SELECTION_OUTLINE): read only when `size`
    // covers them; a host that never sets them gets the renderer's defaults
    // (all zero means "default"). Colours are display (sRGB) values in 0..1.
    float selection_color[3];   // outline of selected instances
    float outline_width_px;     // outline width in output pixels
    float active_color[3];      // outline of the active instance
    float hidden_line_opacity;  // debug lines behind geometry: 0 hides them, 1 draws them fully
    float debug_line_width_px;  // 1 or 2
    float reserved_style;
} cg_render_settings;

typedef struct cg_frame_info
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint64 frames_submitted;
    cg_uint32 accumulated_frames;  // frames blended into the current still image
    cg_uint32 converged;           // non-zero once further frames change little
    cg_uint32 render_width;        // internal resolution before upscaling
    cg_uint32 render_height;
    float gpu_milliseconds;  // last completed frame; 0 when unknown
    // Appended: written only when `size` covers them. The last completed
    // frame's GPU time by stage, in milliseconds; 0 when unknown.
    float gpu_visibility_ms;  // primary visibility and materials
    float gpu_lighting_ms;    // path tracing and accumulation
    float gpu_denoise_ms;
    float gpu_post_ms;  // bloom, exposure, resolve and present
    // Appended (ADR 0036): written only when `size` covers it. The tier the
    // frame was rendered at (CG_QUALITY_LOW .. CG_QUALITY_CINEMATIC), which
    // CG_QUALITY_AUTO chooses.
    cg_uint32 quality_tier;
} cg_frame_info;

typedef struct cg_frame_status
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint64 frames_submitted;
    cg_uint64 frames_completed;  // submitted frames the GPU has finished
    cg_uint32 latest_ready;      // non-zero: capture_screenshot returns without waiting
    cg_uint32 reserved;
    // Appended (CG_CAPABILITY_PRESENT): written only when `size` covers them.
    cg_uint64 frames_presented;    // frames handed to a present target's swapchain
    cg_uint32 present_flags;       // CG_PRESENT_STATUS_*
    cg_uint32 refresh_millihertz;  // refresh rate display pacing follows; 0 when unknown
} cg_frame_status;

// cg_frame_status::present_flags.
#define CG_PRESENT_STATUS_ATTACHED (1U << 0)  // a present target is attached
#define CG_PRESENT_STATUS_OCCLUDED                                                                 \
    (1U << 1)  // the last present was not shown (window minimised or hidden)

// cg_present_target_desc::pacing.
// UNLIMITED: wait_for_next_frame returns as soon as the swapchain accepts
// another frame. A GPU faster than the display renders frames it never shows.
#define CG_PRESENT_PACING_UNLIMITED 0U
// DISPLAY: no more frames than the display shows. When frames take less than a
// refresh, wait_for_next_frame also holds the next one back so that it starts
// just in time for the following refresh; a GPU slower than the display runs
// as fast as it can and is never rounded down to a fraction of the refresh.
#define CG_PRESENT_PACING_DISPLAY 1U

// Appended (CG_CAPABILITY_PRESENT): a native window to present into.
typedef struct cg_present_target_desc
{
    cg_uint32 size;
    cg_uint32 version;
    // Borrowed window: HWND on Windows. It must outlive its attachment. Null
    // detaches the current target and makes the device headless again.
    const void* native_window;
    // The window's client size in physical pixels, 16 to 16384. The device and
    // its swapchain are resized to it.
    cg_uint32 width;
    cg_uint32 height;
    // Frames the host may queue ahead of the display, 1 to 3; 0 means 1, the
    // lowest latency.
    cg_uint32 max_frame_latency;
    cg_uint32 pacing;  // CG_PRESENT_PACING_*
} cg_present_target_desc;

typedef struct cg_plugin_info
{
    cg_uint32 size;
    cg_uint32 version;
    const char* name;
    cg_uint64 capabilities;
} cg_plugin_info;

typedef struct cg_plugin_api
{
    cg_uint32 size;
    cg_uint32 version;
    cg_uint32 abi_version;
    cg_uint32 reserved;
    cg_result(CG_CALL* get_info)(cg_plugin_info* out_info);
    cg_result(CG_CALL* create_device)(const cg_device_desc* desc, cg_device* out_device);
    cg_result(CG_CALL* destroy_device)(cg_device device);
    cg_result(CG_CALL* resize_device)(cg_device device, cg_uint32 width, cg_uint32 height);
    cg_result(CG_CALL* create_scene)(cg_device device, const cg_scene_desc* desc,
                                     cg_scene* out_scene);
    cg_result(CG_CALL* destroy_scene)(cg_device device, cg_scene scene);
    cg_result(CG_CALL* create_view)(cg_scene scene, const cg_view_desc* desc, cg_view* out_view);
    cg_result(CG_CALL* update_view)(cg_view view, const cg_view_desc* desc);
    cg_result(CG_CALL* destroy_view)(cg_scene scene, cg_view view);
    cg_result(CG_CALL* create_mesh)(cg_device device, const cg_mesh_desc* desc, cg_mesh* out_mesh);
    cg_result(CG_CALL* destroy_mesh)(cg_device device, cg_mesh mesh);
    cg_result(CG_CALL* create_material)(cg_device device, const cg_material_desc* desc,
                                        cg_material* out_material);
    cg_result(CG_CALL* update_material)(cg_material material, const cg_material_desc* desc);
    cg_result(CG_CALL* destroy_material)(cg_device device, cg_material material);
    cg_result(CG_CALL* create_instance)(cg_scene scene, const cg_instance_desc* desc,
                                        cg_instance* out_instance);
    cg_result(CG_CALL* update_instance)(cg_instance instance, const cg_instance_desc* desc);
    cg_result(CG_CALL* destroy_instance)(cg_scene scene, cg_instance instance);
    cg_result(CG_CALL* create_light)(cg_scene scene, const cg_light_desc* desc,
                                     cg_light* out_light);
    cg_result(CG_CALL* update_light)(cg_light light, const cg_light_desc* desc);
    cg_result(CG_CALL* destroy_light)(cg_scene scene, cg_light light);
    // CG_CAPABILITY_DEBUG_LINES. Replaces the scene's debug lines (world
    // space, colours sRGB with alpha); they stay drawn in every frame until
    // the next call, and a count of 0 clears them. Lines are depth-tested
    // against the scene; hidden parts use hidden_line_opacity. The Photon
    // renderer draws up to 32768 lines and rejects more with
    // CG_ERROR_LIMIT_EXCEEDED.
    cg_result(CG_CALL* draw_debug_lines)(cg_scene scene, const cg_debug_line* lines,
                                         cg_uint32 line_count);
    cg_result(CG_CALL* submit_frame)(cg_device device, cg_scene scene, cg_view view);
    cg_result(CG_CALL* capture_screenshot)(cg_device device, cg_image* in_out_image);

    // Appended entries. Check the returned table size and the capability bit
    // before calling any of them.
    // CG_CAPABILITY_ANALYTIC_SHAPES. Destroy with destroy_mesh.
    cg_result(CG_CALL* create_shape_mesh)(cg_device device, const cg_shape_desc* desc,
                                          cg_mesh* out_mesh);
    // CG_CAPABILITY_PBR_MATERIALS. Destroy with destroy_material.
    cg_result(CG_CALL* create_pbr_material)(cg_device device, const cg_pbr_material_desc* desc,
                                            cg_material* out_material);
    cg_result(CG_CALL* update_pbr_material)(cg_material material, const cg_pbr_material_desc* desc);
    // CG_CAPABILITY_ENVIRONMENT.
    cg_result(CG_CALL* set_environment)(cg_scene scene, const cg_environment_desc* desc);
    // CG_CAPABILITY_PROGRESSIVE.
    cg_result(CG_CALL* set_render_settings)(cg_device device, const cg_render_settings* settings);
    cg_result(CG_CALL* get_frame_info)(cg_device device, cg_frame_info* out_info);
    // CG_CAPABILITY_FRAME_STATUS. Never blocks.
    cg_result(CG_CALL* query_frame_status)(cg_device device, cg_frame_status* out_status);
    // CG_CAPABILITY_FRAME_CAPTURE. Reads back frame `frame_index` (0 for the
    // first frame the device submitted), waiting for the GPU to finish it if
    // needed; like capture_screenshot otherwise. Only the last two submitted
    // frames are resident: older ones (or frames dropped by a resize or a
    // quality change) return CG_ERROR_INVALID_STATE.
    cg_result(CG_CALL* capture_frame)(cg_device device, cg_uint64 frame_index,
                                      cg_image* in_out_image);
    // CG_CAPABILITY_PRESENT. Attaches a window swapchain to the device (which
    // may have been created headless), resizes it, or, with a null window,
    // detaches it. While a target is attached, submit_frame renders into the
    // swapchain's next image and presents it, and frames are not copied for
    // read-back unless request_frame_capture asked for them.
    cg_result(CG_CALL* set_present_target)(cg_device device, const cg_present_target_desc* desc);
    // CG_CAPABILITY_PRESENT. Blocks until the attached swapchain can accept the
    // next frame (with CG_PRESENT_PACING_DISPLAY, until that frame should
    // start), at most `timeout_ms` milliseconds. CG_ERROR_TIMEOUT when the
    // time ran out, CG_ERROR_INVALID_STATE without a target. Call it on the
    // submitting thread right before sampling the input the frame shows.
    cg_result(CG_CALL* wait_for_next_frame)(cg_device device, cg_uint32 timeout_ms);
    // CG_CAPABILITY_PRESENT. Makes the next `frame_count` frames submitted
    // while a target is attached also copy their image, so capture_frame and
    // capture_screenshot can read them; 0 cancels a pending request. Headless
    // devices copy every frame regardless.
    cg_result(CG_CALL* request_frame_capture)(cg_device device, cg_uint32 frame_count);
} cg_plugin_api;

typedef cg_result(CG_CALL* cg_get_plugin_api_fn)(cg_uint32 requested_abi_version,
                                                 cg_plugin_api* in_out_api);

CG_PLUGIN_EXPORT cg_result CG_CALL cgGetPluginApi(cg_uint32 requested_abi_version,
                                                  cg_plugin_api* in_out_api);

#ifdef __cplusplus
}
#endif

#endif
