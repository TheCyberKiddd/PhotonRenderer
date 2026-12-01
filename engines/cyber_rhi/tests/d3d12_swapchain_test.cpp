// The D3D12 swapchain against a real, hidden window: the frame-latency wait,
// copying a presented image back (how a host captures a frame it presents),
// and resizing and recreating far more often than the attachment heap has
// descriptors, which a long editor session does.

#include <cyber/core/types.h>
#include <cyber/memory/heap_allocator.h>
#include <cyber/memory/span.h>
#include <cyber/rhi/backend.h>
#include <cyber/rhi/buffer.h>
#include <cyber/rhi/command_list.h>
#include <cyber/rhi/d3d12.h>
#include <cyber/rhi/device.h>
#include <cyber/rhi/render_pass.h>
#include <cyber/rhi/resource_state.h>
#include <cyber/rhi/submission.h>
#include <cyber/rhi/swapchain.h>
#include <cyber/rhi/texture.h>
#include <cyber/test/test.h>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <utility>
#include <windows.h>

using namespace cyber::rhi;
using cyber::core::u32;
using cyber::core::u64;
using cyber::core::u8;
using cyber::memory::Byte;
using cyber::memory::HeapAllocator;
using cyber::memory::Span;

namespace
{

constexpr u64 kSecond = 1000000000ULL;

// A window that is never shown: a flip-model swapchain works on it, and the
// test never puts anything on the user's desktop.
class HiddenWindow
{
public:
    HiddenWindow(int width, int height) noexcept
    {
        WNDCLASSW windowClass{};
        windowClass.lpfnWndProc = &DefWindowProcW;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = L"CyberRhiSwapchainTest";
        RegisterClassW(&windowClass);
        m_window =
            CreateWindowExW(0, L"CyberRhiSwapchainTest", L"swapchain test", WS_OVERLAPPEDWINDOW, 0,
                            0, width, height, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    }

    ~HiddenWindow()
    {
        if (m_window != nullptr)
        {
            DestroyWindow(m_window);
        }
    }

    HiddenWindow(const HiddenWindow&) = delete;
    HiddenWindow& operator=(const HiddenWindow&) = delete;

    [[nodiscard]] HWND Handle() const noexcept
    {
        return m_window;
    }

private:
    HWND m_window = nullptr;
};

[[nodiscard]] bool OpenSoftwareDevice(Device& out, HeapAllocator& heap) noexcept
{
    const Backend* backend = D3D12Backend();
    if (backend == nullptr)
    {
        return false;
    }
    const u32 count = backend->enumerateAdapters(nullptr, 0);
    if (count == 0)
    {
        return false;
    }
    DeviceDesc desc{};
    desc.backend = backend;
    desc.adapterIndex = count - 1;  // WARP: present everywhere, fewest driver variables
    desc.validation = ValidationLevel::Off;
    auto created = Device::Create(desc, heap);
    if (!created)
    {
        return false;
    }
    out = std::move(created.Value());
    return true;
}

[[nodiscard]] SwapChainDesc LowLatencyDesc(HWND window, u32 width, u32 height) noexcept
{
    SwapChainDesc desc{};
    desc.surface.nativeWindow = window;
    desc.surface.width = width;
    desc.surface.height = height;
    desc.format = Format::BGRA8Unorm;
    desc.imageCount = 3;
    desc.presentMode = PresentMode::Mailbox;
    desc.maxFrameLatency = 1;
    desc.label = "test viewport";
    return desc;
}

// Clears the acquired image, copies it into `readback`, and presents it.
[[nodiscard]] bool PresentClearedFrame(Device& device, SwapChain& swapchain, CommandList& list,
                                       FenceHandle fence, u64 fenceValue, BufferHandle readback,
                                       u32 rowPitch, float red) noexcept
{
    auto frame = swapchain.AcquireNextImage();
    if (!frame)
    {
        return false;
    }
    const SwapChainInfo info = swapchain.Info();
    const TextureBarrier toTarget{frame.Value().texture, SubresourceRange{}, ResourceState::Present,
                                  ResourceState::RenderTarget};
    const TextureBarrier toCopy{frame.Value().texture, SubresourceRange{},
                                ResourceState::RenderTarget, ResourceState::CopySource};
    const TextureBarrier toPresent{frame.Value().texture, SubresourceRange{},
                                   ResourceState::CopySource, ResourceState::Present};
    ColorAttachment attachment{};
    attachment.view = frame.Value().view;
    attachment.loadOp = LoadOp::Clear;
    attachment.storeOp = StoreOp::Store;
    attachment.clearValue = ClearColorValue::Of(red, 0.25f, 0.5f, 1.0f);
    RenderPassDesc pass{};
    pass.colorAttachments = Span<const ColorAttachment>(&attachment, 1);
    pass.label = "test clear";
    BufferTextureCopy copy{};
    copy.buffer = readback;
    copy.bufferRowPitch = rowPitch;
    copy.texture = frame.Value().texture;
    copy.width = info.width;
    copy.height = info.height;
    if (!list.Begin() || !list.Barrier({}, Span<const TextureBarrier>(&toTarget, 1)) ||
        !list.BeginRenderPass(pass) || !list.EndRenderPass() ||
        !list.Barrier({}, Span<const TextureBarrier>(&toCopy, 1)) ||
        !list.CopyTextureToBuffer(copy) ||
        !list.Barrier({}, Span<const TextureBarrier>(&toPresent, 1)) || !list.End())
    {
        return false;
    }
    const CommandListHandle handle = list.Handle();
    const FenceSignal signal{fence, fenceValue};
    SubmitDesc submit{};
    submit.queue = QueueKind::Graphics;
    submit.commandLists = Span<const CommandListHandle>(&handle, 1);
    submit.signals = Span<const FenceSignal>(&signal, 1);
    return device.Submit(submit).IsOk() && swapchain.Present().IsOk();
}

}  // namespace

CG_TEST(d3d12_swapchain_waits_presents_and_reads_back)
{
    HiddenWindow window(320, 200);
    CG_REQUIRE(window.Handle() != nullptr);
    HeapAllocator heap;
    Device device;
    if (!OpenSoftwareDevice(device, heap))
    {
        CG_SKIP("no Direct3D 12 device");
    }

    auto created = device.CreateSwapChain(LowLatencyDesc(window.Handle(), 160, 96));
    CG_REQUIRE(static_cast<bool>(created));
    SwapChain swapchain = std::move(created.Value());
    CG_EXPECT_EQ(swapchain.Info().maxFrameLatency, u32{1});
    CG_EXPECT_EQ(swapchain.Info().imageCount, u32{3});

    constexpr u32 kRowPitch = 768;  // 160 * 4 rounded up to 256
    BufferDesc readbackDesc{};
    readbackDesc.usage = BufferUsage::Readback | BufferUsage::CopyDestination;
    readbackDesc.sizeBytes = static_cast<u64>(kRowPitch) * 96;
    auto readback = device.CreateBuffer(readbackDesc);
    CG_REQUIRE(static_cast<bool>(readback));
    auto fence = device.CreateFence(FenceDesc{});
    CG_REQUIRE(static_cast<bool>(fence));
    auto list = device.CreateCommandList(CommandListDesc{});
    CG_REQUIRE(static_cast<bool>(list));

    // A frame-latency loop: wait, draw, present. With a latency of one the
    // wait returns once the previous frame has left the queue.
    u64 fenceValue = 0;
    for (u32 frame = 0; frame < 6; ++frame)
    {
        CG_REQUIRE(swapchain.WaitForNextFrame(5 * kSecond).IsOk());
        // A second wait before presenting keeps the frame it already has.
        CG_REQUIRE(swapchain.WaitForNextFrame(0).IsOk());
        if (fenceValue > 0)
        {
            CG_REQUIRE(device.WaitFence(fence.Value(), fenceValue).IsOk());
        }
        CG_REQUIRE(PresentClearedFrame(device, swapchain, list.Value(), fence.Value(), ++fenceValue,
                                       readback.Value(), kRowPitch, 1.0f));
    }
    CG_EXPECT_EQ(swapchain.Info().presentCount, static_cast<u64>(6));

    // The presented image was copied out in the same submission: BGRA in
    // memory, the clear colour (1, 0.25, 0.5) in 8-bit UNORM.
    CG_REQUIRE(device.WaitFence(fence.Value(), fenceValue).IsOk());
    u8 pixel[4] = {};
    const u64 center = static_cast<u64>(48) * kRowPitch + static_cast<u64>(80) * 4;
    CG_REQUIRE(
        device.ReadBuffer(readback.Value(), center, Span<Byte>(reinterpret_cast<Byte*>(pixel), 4))
            .IsOk());
    CG_EXPECT_EQ(pixel[2], u8{255});
    CG_EXPECT_TRUE(pixel[1] >= 63 && pixel[1] <= 65);
    CG_EXPECT_TRUE(pixel[0] >= 127 && pixel[0] <= 129);
    CG_EXPECT_EQ(pixel[3], u8{255});

    // The latency can be raised and lowered on a live swapchain.
    CG_EXPECT_TRUE(swapchain.SetMaximumFrameLatency(2).IsOk());
    CG_EXPECT_EQ(swapchain.Info().maxFrameLatency, u32{2});
    CG_EXPECT_TRUE(swapchain.SetMaximumFrameLatency(1).IsOk());
}

CG_TEST(d3d12_swapchain_survives_many_resizes_and_recreations)
{
    HiddenWindow window(320, 200);
    CG_REQUIRE(window.Handle() != nullptr);
    HeapAllocator heap;
    Device device;
    if (!OpenSoftwareDevice(device, heap))
    {
        CG_SKIP("no Direct3D 12 device");
    }

    constexpr u32 kRowPitch = 1536;  // 330 * 4 rounded up to 256
    BufferDesc readbackDesc{};
    readbackDesc.usage = BufferUsage::Readback | BufferUsage::CopyDestination;
    readbackDesc.sizeBytes = static_cast<u64>(kRowPitch) * 210;
    auto readback = device.CreateBuffer(readbackDesc);
    CG_REQUIRE(static_cast<bool>(readback));
    auto fence = device.CreateFence(FenceDesc{});
    CG_REQUIRE(static_cast<bool>(fence));
    auto list = device.CreateCommandList(CommandListDesc{});
    CG_REQUIRE(static_cast<bool>(list));
    u64 fenceValue = 0;

    // Each resize replaces three images. Three hundred of them would need 900
    // render-target descriptors if each resize took new ones; the attachment
    // heap has 256.
    {
        auto created = device.CreateSwapChain(LowLatencyDesc(window.Handle(), 320, 200));
        CG_REQUIRE(static_cast<bool>(created));
        SwapChain swapchain = std::move(created.Value());
        for (u32 resize = 0; resize < 300; ++resize)
        {
            const u32 width = resize % 2 == 0 ? 330 : 320;
            const u32 height = resize % 2 == 0 ? 210 : 200;
            CG_REQUIRE(swapchain.Resize(width, height).IsOk());
        }
        CG_EXPECT_EQ(swapchain.Info().width, u32{320});
        CG_REQUIRE(swapchain.WaitForNextFrame(5 * kSecond).IsOk());
        CG_REQUIRE(PresentClearedFrame(device, swapchain, list.Value(), fence.Value(), ++fenceValue,
                                       readback.Value(), kRowPitch, 0.5f));
        CG_REQUIRE(device.WaitFence(fence.Value(), fenceValue).IsOk());
    }

    // A host that attaches and detaches a window over and over reuses the
    // device's swapchain slot, and with it the slot's descriptors.
    for (u32 attach = 0; attach < 100; ++attach)
    {
        auto created = device.CreateSwapChain(LowLatencyDesc(window.Handle(), 330, 210));
        CG_REQUIRE(static_cast<bool>(created));
        SwapChain swapchain = std::move(created.Value());
        CG_REQUIRE(swapchain.WaitForNextFrame(5 * kSecond).IsOk());
        CG_REQUIRE(PresentClearedFrame(device, swapchain, list.Value(), fence.Value(), ++fenceValue,
                                       readback.Value(), kRowPitch, 0.0f));
        CG_REQUIRE(device.WaitFence(fence.Value(), fenceValue).IsOk());
    }

    // Ordinary textures still create and destroy normally after the
    // swapchains gave their table entries back.
    TextureDesc textureDesc{};
    textureDesc.dimension = TextureDimension::Dim2D;
    textureDesc.format = Format::RGBA8Unorm;
    textureDesc.usage = TextureUsage::Sampled;
    textureDesc.width = 8;
    textureDesc.height = 8;
    for (u32 i = 0; i < 8; ++i)
    {
        auto texture = device.CreateTexture(textureDesc);
        CG_REQUIRE(static_cast<bool>(texture));
        CG_EXPECT_TRUE(device.DestroyTexture(texture.Value()).IsOk());
    }
}

#else

CG_TEST(d3d12_swapchain_needs_windows)
{
    CG_SKIP("Direct3D 12 presentation needs Windows");
}

#endif
