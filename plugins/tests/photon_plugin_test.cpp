#include <cyber/plugin_host/renderer_plugin.h>
#include <cyber/test/test.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{

template <typename T>
void Initialize(T& value)
{
    value = {};
    value.size = static_cast<cg_uint32>(sizeof(T));
    value.version = CG_STRUCT_VERSION_1;
}

constexpr cg_uint64 kCapabilities = CG_CAPABILITY_SCENE_RENDERING | CG_CAPABILITY_SCREENSHOT |
                                    CG_CAPABILITY_PBR_MATERIALS | CG_CAPABILITY_ANALYTIC_SHAPES |
                                    CG_CAPABILITY_ENVIRONMENT | CG_CAPABILITY_HEADLESS |
                                    CG_CAPABILITY_PROGRESSIVE;

void Identity(float m[16])
{
    for (int i = 0; i < 16; ++i)
    {
        m[i] = (i % 5 == 0) ? 1.0f : 0.0f;
    }
}

}  // namespace

CG_TEST(photon_plugin_rejects_triangle_meshes_and_windows)
{
    auto loaded =
        cyber::plugin_host::RendererPlugin::Load(CYBER_TEST_PHOTON_PLUGIN_PATH, kCapabilities);
    CG_REQUIRE(loaded);
    const cg_plugin_api& api = loaded.Value().Api();
    CG_REQUIRE(api.size >= sizeof(cg_plugin_api));

    cg_device_desc desc{};
    Initialize(desc);
    desc.width = 64;
    desc.height = 64;
    int fakeWindow = 0;
    desc.native_window = &fakeWindow;
    cg_device device = nullptr;
    CG_EXPECT_EQ(api.create_device(&desc, &device), CG_ERROR_UNSUPPORTED);
    CG_EXPECT_TRUE(device == nullptr);
}

CG_TEST(photon_plugin_renders_a_lit_scene_headless)
{
    auto loaded =
        cyber::plugin_host::RendererPlugin::Load(CYBER_TEST_PHOTON_PLUGIN_PATH, kCapabilities);
    CG_REQUIRE(loaded);
    const cg_plugin_api& api = loaded.Value().Api();

    constexpr cg_uint32 kWidth = 160;
    constexpr cg_uint32 kHeight = 96;
    cg_device_desc deviceDesc{};
    Initialize(deviceDesc);
    deviceDesc.width = kWidth;
    deviceDesc.height = kHeight;
    cg_device device = nullptr;
    const cg_result created = api.create_device(&deviceDesc, &device);
    if (created == CG_ERROR_UNSUPPORTED)
    {
        CG_SKIP("no Direct3D 12 device");
    }
    CG_REQUIRE(created == CG_SUCCESS);

    cg_scene_desc sceneDesc{};
    Initialize(sceneDesc);
    cg_scene scene = nullptr;
    CG_REQUIRE(api.create_scene(device, &sceneDesc, &scene) == CG_SUCCESS);

    cg_environment_desc environment{};
    Initialize(environment);
    environment.sun_direction[0] = 0.4f;
    environment.sun_direction[1] = 0.7f;
    environment.sun_direction[2] = 0.6f;
    environment.sun_intensity = 10.0f;
    environment.sun_angular_radius_radians = 0.00468f;
    CG_REQUIRE(api.set_environment(scene, &environment) == CG_SUCCESS);

    cg_shape_desc plane{};
    Initialize(plane);
    plane.shape = CG_SHAPE_PLANE;
    cg_shape_desc sphere{};
    Initialize(sphere);
    sphere.shape = CG_SHAPE_SPHERE;
    cg_mesh planeMesh = nullptr;
    cg_mesh sphereMesh = nullptr;
    CG_REQUIRE(api.create_shape_mesh(device, &plane, &planeMesh) == CG_SUCCESS);
    CG_REQUIRE(api.create_shape_mesh(device, &sphere, &sphereMesh) == CG_SUCCESS);

    cg_pbr_material_desc stone{};
    Initialize(stone);
    stone.base_color[0] = stone.base_color[1] = stone.base_color[2] = 0.6f;
    stone.roughness = 0.6f;
    stone.ior = 1.5f;
    stone.specular = 1.0f;
    stone.pattern_scale = 1.0f;
    cg_material material = nullptr;
    CG_REQUIRE(api.create_pbr_material(device, &stone, &material) == CG_SUCCESS);

    cg_instance_desc ground{};
    Initialize(ground);
    ground.mesh = planeMesh;
    ground.material = material;
    Identity(ground.transform);
    cg_instance groundInstance = nullptr;
    CG_REQUIRE(api.create_instance(scene, &ground, &groundInstance) == CG_SUCCESS);

    cg_instance_desc ball = ground;
    ball.mesh = sphereMesh;
    ball.transform[13] = 1.0f;
    cg_instance ballInstance = nullptr;
    CG_REQUIRE(api.create_instance(scene, &ball, &ballInstance) == CG_SUCCESS);

    // Camera at (0, 1.5, 6) looking down -Z, 60 degree vertical field of view.
    cg_view_desc viewDesc{};
    Initialize(viewDesc);
    Identity(viewDesc.view);
    viewDesc.view[13] = -1.5f;
    viewDesc.view[14] = -6.0f;
    const float tanY = std::tan(0.5f * 1.0472f);
    Identity(viewDesc.projection);
    viewDesc.projection[5] = 1.0f / tanY;
    viewDesc.projection[0] =
        viewDesc.projection[5] * static_cast<float>(kHeight) / static_cast<float>(kWidth);
    cg_view view = nullptr;
    CG_REQUIRE(api.create_view(scene, &viewDesc, &view) == CG_SUCCESS);

    for (int frame = 0; frame < 24; ++frame)
    {
        CG_REQUIRE(api.submit_frame(device, scene, view) == CG_SUCCESS);
    }

    std::vector<unsigned char> pixels(kWidth * kHeight * 4);
    cg_image image{};
    Initialize(image);
    image.format = CG_PIXEL_FORMAT_RGBA8_SRGB;
    image.width = kWidth;
    image.height = kHeight;
    image.row_stride_bytes = kWidth * 4;
    image.capacity_bytes = pixels.size();
    image.pixels = pixels.data();
    CG_REQUIRE(api.capture_screenshot(device, &image) == CG_SUCCESS);

    // Sky at the top: blue dominates. Ground at the bottom: lit, not black.
    const unsigned char* top = &pixels[(4 * kWidth + kWidth / 2) * 4];
    const unsigned char* bottom = &pixels[((kHeight - 4) * kWidth + kWidth / 2) * 4];
    CG_EXPECT_TRUE(top[2] > top[0]);
    CG_EXPECT_TRUE(bottom[0] + bottom[1] + bottom[2] > 60);
    // A render size below the output still fills the whole image (the
    // bottom-right corner is ground, not the unwritten part of the buffers).
    const unsigned char* corner = &pixels[((kHeight - 2) * kWidth + kWidth - 2) * 4];
    CG_EXPECT_TRUE(corner[0] + corner[1] + corner[2] > 60);

    cg_frame_info info{};
    Initialize(info);
    CG_REQUIRE(api.get_frame_info(device, &info) == CG_SUCCESS);
    CG_EXPECT_EQ(info.frames_submitted, static_cast<cg_uint64>(24));
    CG_EXPECT_TRUE(info.accumulated_frames > 0);

    // Pipelined read-back: the last two frames are resident, older ones not.
    CG_REQUIRE(api.capture_frame != nullptr);
    CG_EXPECT_EQ(api.capture_frame(device, 23, &image), CG_SUCCESS);
    CG_EXPECT_EQ(api.capture_frame(device, 22, &image), CG_SUCCESS);
    CG_EXPECT_EQ(api.capture_frame(device, 21, &image), CG_ERROR_INVALID_STATE);
    CG_EXPECT_EQ(api.capture_frame(device, 24, &image), CG_ERROR_INVALID_STATE);

    // Deterministic frame model (ADR 0034): a still view settles once the
    // probes have frozen and the exposure has adapted, about two seconds of
    // still time however many frames that is, and the device reports it. The
    // scalability controller (ADR 0036) keeps a fixed Cinematic tier's render
    // size within [50%, 150%] of the output (above 100% it supersamples), and
    // any render size fills the whole image.
    cg_render_settings settings{};
    Initialize(settings);
    settings.quality = CG_QUALITY_CINEMATIC;
    settings.frame_budget_ms = 16.667f;
    CG_REQUIRE(api.set_render_settings(device, &settings) == CG_SUCCESS);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    do
    {
        CG_REQUIRE(api.submit_frame(device, scene, view) == CG_SUCCESS);
        CG_REQUIRE(api.get_frame_info(device, &info) == CG_SUCCESS);
    } while (info.converged == 0 && std::chrono::steady_clock::now() < deadline);
    CG_REQUIRE(api.capture_screenshot(device, &image) == CG_SUCCESS);
    CG_REQUIRE(api.get_frame_info(device, &info) == CG_SUCCESS);
    CG_EXPECT_TRUE(info.converged != 0);
    CG_EXPECT_TRUE(info.render_width >= kWidth / 2 && info.render_width <= kWidth * 3 / 2);
    CG_EXPECT_TRUE(info.render_height >= kHeight / 2 && info.render_height <= kHeight * 3 / 2);
    CG_EXPECT_TRUE(bottom[0] + bottom[1] + bottom[2] > 60);
    CG_EXPECT_TRUE(corner[0] + corner[1] + corner[2] > 60);
    CG_EXPECT_EQ(info.quality_tier, static_cast<cg_uint32>(CG_QUALITY_CINEMATIC));

    // Automatic quality (ADR 0036): accepted, renders, and reports the tier it
    // chose; values past it are still rejected.
    settings.quality = CG_QUALITY_AUTO;
    CG_REQUIRE(api.set_render_settings(device, &settings) == CG_SUCCESS);
    for (int frame = 0; frame < 16; ++frame)
    {
        CG_REQUIRE(api.submit_frame(device, scene, view) == CG_SUCCESS);
    }
    CG_REQUIRE(api.capture_screenshot(device, &image) == CG_SUCCESS);
    CG_REQUIRE(api.get_frame_info(device, &info) == CG_SUCCESS);
    CG_EXPECT_TRUE(info.quality_tier <= CG_QUALITY_CINEMATIC);
    CG_EXPECT_TRUE(bottom[0] + bottom[1] + bottom[2] > 60);
    settings.quality = CG_QUALITY_AUTO + 1;
    CG_EXPECT_EQ(api.set_render_settings(device, &settings), CG_ERROR_INVALID_ARGUMENT);

    // Resources in use cannot be destroyed out of order.
    CG_EXPECT_EQ(api.destroy_material(device, material), CG_ERROR_INVALID_STATE);
    CG_REQUIRE(api.destroy_view(scene, view) == CG_SUCCESS);
    CG_REQUIRE(api.destroy_instance(scene, ballInstance) == CG_SUCCESS);
    CG_REQUIRE(api.destroy_instance(scene, groundInstance) == CG_SUCCESS);
    CG_REQUIRE(api.destroy_material(device, material) == CG_SUCCESS);
    CG_REQUIRE(api.destroy_mesh(device, planeMesh) == CG_SUCCESS);
    CG_REQUIRE(api.destroy_mesh(device, sphereMesh) == CG_SUCCESS);
    CG_REQUIRE(api.destroy_scene(device, scene) == CG_SUCCESS);
    CG_REQUIRE(api.destroy_device(device) == CG_SUCCESS);
}
