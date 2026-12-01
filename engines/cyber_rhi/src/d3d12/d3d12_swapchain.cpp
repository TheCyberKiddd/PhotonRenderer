#include "d3d12_internal.h"

#if defined(CYBER_RHI_HAS_D3D12)

#include <cyber/core/log.h>
#include <cyber/rhi/swapchain.h>

#include <cstdio>

namespace cyber::rhi::detail
{
namespace
{

using cyber::core::Error;
using cyber::core::ErrorCode;
using cyber::core::Result;
using cyber::core::Status;
using cyber::core::u32;
using cyber::core::u64;
using cyber::memory::kInvalidHandleIndex;

[[nodiscard]] Status<Error> StatusError(ErrorCode code, const char* message) noexcept
{
    return Status<Error>::Err(Error{code, message});
}

// Flip-model swapchains take no sRGB buffer formats: the buffers are created in
// the linear twin and the back-buffer views (and the reported format) keep the
// sRGB one, which is how D3D12 presents sRGB.
[[nodiscard]] DXGI_FORMAT SwapChainBufferFormat(Format format) noexcept
{
    switch (format)
    {
    case Format::BGRA8UnormSrgb:
        return ToDxgiFormat(Format::BGRA8Unorm);
    case Format::RGBA8UnormSrgb:
        return ToDxgiFormat(Format::RGBA8Unorm);
    default:
        return ToDxgiFormat(format);
    }
}

[[nodiscard]] u32 NextGeneration(u32 current) noexcept
{
    const u32 next = current + 1;
    return next == 0 ? 1 : next;
}

[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE CpuRtvHandle(D3D12Device& device, u32 index) noexcept
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = device.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * device.rtvDescriptorSize;
    return handle;
}

// Every mode presents with `FLIP_DISCARD`. Which frames reach the screen is the
// sync interval's business (Fifo waits for the refresh, Mailbox and Immediate do
// not), not the swap effect's: `FLIP_SEQUENTIAL` only keeps a back buffer's
// contents after a present, which no caller relies on because every frame is
// drawn in full, and it keeps the surface out of the display's overlay planes.
[[nodiscard]] DXGI_SWAP_EFFECT ToSwapEffect(PresentMode mode) noexcept
{
    (void)mode;
    return DXGI_SWAP_EFFECT_FLIP_DISCARD;
}

// A timeout in nanoseconds as Win32 milliseconds, rounded up so a short wait
// never turns into a poll.
[[nodiscard]] DWORD WaitMilliseconds(u64 timeoutNanoseconds) noexcept
{
    if (timeoutNanoseconds == kInfiniteWaitNanoseconds)
    {
        return INFINITE;
    }
    const u64 milliseconds = (timeoutNanoseconds + 999999ULL) / 1000000ULL;
    return milliseconds >= static_cast<u64>(INFINITE) ? INFINITE - 1
                                                      : static_cast<DWORD>(milliseconds);
}

// Retires the texture and view entries a swapchain's images use. The image
// resources belong to the surface, so the texture entries are only released
// here, never through `destroyTexture`. On a resize the entries stay reserved
// for the new images; when the swapchain goes away (`returnSlots`) they go back
// to the device's free lists. Render-target descriptors always stay with the
// swapchain slot.
void ReleaseImages(D3D12Device& device, D3D12SwapChainSlot& slot, bool returnSlots) noexcept
{
    for (u32 index = 0; index < kMaxSwapChainImages; ++index)
    {
        if (slot.views[index].IsValid())
        {
            D3D12ViewSlot* view = Resolve(device, slot.views[index]);
            if (view != nullptr)
            {
                view->alive = false;
                view->generation = NextGeneration(view->generation);
                view->texture = TextureHandle{};
            }
            slot.views[index] = TextureViewHandle{};
        }
        if (slot.textures[index].IsValid())
        {
            D3D12TextureSlot* texture = Resolve(device, slot.textures[index]);
            if (texture != nullptr)
            {
                if (texture->resource != nullptr)
                {
                    texture->resource->Release();
                    texture->resource = nullptr;
                }
                texture->alive = false;
                texture->generation = NextGeneration(texture->generation);
            }
            slot.textures[index] = TextureHandle{};
        }
        if (returnSlots && slot.hasImageSlots[index])
        {
            // A reused entry must look like any other free one: not owned by a
            // surface, so a texture created into it can be destroyed normally.
            if (slot.textureSlots[index] < device.textures.Size())
            {
                device.textures[slot.textureSlots[index]].swapChainOwned = false;
            }
            (void)device.freeTextureSlots.TryPushBack(slot.textureSlots[index]);
            (void)device.freeViewSlots.TryPushBack(slot.viewSlots[index]);
            slot.hasImageSlots[index] = false;
        }
    }
}

// Table entries for image `imageIndex`: the ones reserved on an earlier
// creation or resize, else fresh ones from the free lists or the end of the
// tables.
[[nodiscard]] Status<Error> ReserveImageSlots(D3D12Device& device, D3D12SwapChainSlot& slot,
                                              u32 imageIndex) noexcept
{
    if (slot.hasImageSlots[imageIndex])
    {
        return Status<Error>::Ok();
    }
    u32 textureIndex = kInvalidHandleIndex;
    if (device.freeTextureSlots.Size() > 0)
    {
        textureIndex = device.freeTextureSlots[device.freeTextureSlots.Size() - 1];
        (void)device.freeTextureSlots.TryResize(device.freeTextureSlots.Size() - 1);
    }
    else
    {
        if (!device.textures.TryPushBack(D3D12TextureSlot{}))
        {
            return StatusError(ErrorCode::Internal, "d3d12 backend: texture table growth failed");
        }
        textureIndex = static_cast<u32>(device.textures.Size() - 1);
    }

    u32 viewIndex = kInvalidHandleIndex;
    if (device.freeViewSlots.Size() > 0)
    {
        viewIndex = device.freeViewSlots[device.freeViewSlots.Size() - 1];
        (void)device.freeViewSlots.TryResize(device.freeViewSlots.Size() - 1);
    }
    else
    {
        if (!device.views.TryPushBack(D3D12ViewSlot{}))
        {
            (void)device.freeTextureSlots.TryPushBack(textureIndex);
            return StatusError(ErrorCode::Internal, "d3d12 backend: view table growth failed");
        }
        viewIndex = static_cast<u32>(device.views.Size() - 1);
    }
    slot.textureSlots[imageIndex] = textureIndex;
    slot.viewSlots[imageIndex] = viewIndex;
    slot.hasImageSlots[imageIndex] = true;
    return Status<Error>::Ok();
}

// Takes one image from the surface and publishes it as a texture and a view, so
// a caller can put the swapchain image into a render pass with no extra object.
[[nodiscard]] Status<Error> AdoptImage(D3D12Device& device, D3D12SwapChainSlot& slot,
                                       u32 imageIndex) noexcept
{
    if (imageIndex >= kMaxSwapChainImages)
    {
        return StatusError(ErrorCode::OutOfRange,
                           "d3d12 backend: swapchain image index is out of range");
    }
    // One render-target descriptor per image for the slot's whole life: the
    // attachment heap is never recycled, so allocating one per resize would
    // exhaust it after a few dozen resizes of a window.
    if (slot.rtvDescriptors[imageIndex] == 0)
    {
        if (device.rtvDescriptorsUsed >= kAttachmentDescriptors)
        {
            return StatusError(ErrorCode::OutOfRange,
                               "d3d12 backend: render-target descriptor heap is full");
        }
        slot.rtvDescriptors[imageIndex] = device.rtvDescriptorsUsed++;
    }
    const Status<Error> reserved = ReserveImageSlots(device, slot, imageIndex);
    if (!reserved)
    {
        return reserved;
    }

    ID3D12Resource* resource = nullptr;
    if (FAILED(slot.swapChain->GetBuffer(imageIndex, __uuidof(ID3D12Resource),
                                         reinterpret_cast<void**>(&resource))) ||
        resource == nullptr)
    {
        return StatusError(ErrorCode::Internal, "d3d12 backend: swapchain image is unavailable");
    }

    const u32 textureIndex = slot.textureSlots[imageIndex];
    D3D12TextureSlot& texture = device.textures[textureIndex];
    texture.generation = NextGeneration(texture.generation);
    texture.alive = true;
    texture.swapChainOwned = true;
    texture.resource = resource;
    texture.desc = TextureDesc{};
    texture.desc.format = slot.format;
    texture.desc.dimension = TextureDimension::Dim2D;
    // Flip-model back buffers can be copied from, which is how a host reads a
    // presented frame back without drawing it twice.
    texture.desc.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
    texture.desc.width = slot.width;
    texture.desc.height = slot.height;
    texture.desc.depth = 1;
    texture.desc.arrayLayers = 1;
    texture.desc.mipLevels = 1;
    texture.desc.sampleCount = 1;
    texture.tiling = TextureTiling{};
    texture.tiles = nullptr;
    // Every image gets a name the presentable surface itself is the origin of:
    // a capture shows them grouped, and a leak report names what would be
    // leaked instead of a bare texture index.
    {
        char imageName[96];
        if (slot.label != nullptr && slot.label[0] != '\0')
        {
            std::snprintf(imageName, sizeof(imageName), "%.64s image %u", slot.label, imageIndex);
        }
        else
        {
            std::snprintf(imageName, sizeof(imageName), "swapchain image %u", imageIndex);
        }
        NameObject(resource, imageName);
    }
    for (u32 subresource = 0; subresource < kMaxTrackedSubresources; ++subresource)
    {
        texture.states[subresource] = ResourceState::Present;
        texture.native[subresource] = D3D12_RESOURCE_STATE_PRESENT;
    }

    const u32 descriptorIndex = slot.rtvDescriptors[imageIndex];
    D3D12_RENDER_TARGET_VIEW_DESC viewDesc{};
    viewDesc.Format = ToDxgiFormat(slot.format);
    viewDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device.device->CreateRenderTargetView(resource, &viewDesc,
                                          CpuRtvHandle(device, descriptorIndex));

    const u32 viewIndex = slot.viewSlots[imageIndex];
    D3D12ViewSlot& view = device.views[viewIndex];
    view.generation = NextGeneration(view.generation);
    view.alive = true;
    view.texture = TextureHandle{};
    view.texture.index = textureIndex;
    view.texture.generation = texture.generation;
    view.heap = DescriptorHeapKind::RenderTarget;
    view.desc = TextureViewDesc{};
    view.desc.texture = view.texture;
    view.desc.format = slot.format;
    view.desc.dimension = TextureDimension::Dim2D;
    view.descriptorIndex = descriptorIndex;

    TextureHandle textureHandle = view.texture;
    TextureViewHandle viewHandle;
    viewHandle.index = viewIndex;
    viewHandle.generation = view.generation;
    slot.textures[imageIndex] = textureHandle;
    slot.views[imageIndex] = viewHandle;
    return Status<Error>::Ok();
}

// Adopts every image of the surface.
[[nodiscard]] Status<Error> CreateImages(D3D12Device& device, D3D12SwapChainSlot& slot) noexcept
{
    if (slot.swapChain == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is missing");
    }
    for (u32 index = 0; index < slot.imageCount; ++index)
    {
        const Status<Error> adopted = AdoptImage(device, slot, index);
        if (!adopted)
        {
            ReleaseImages(device, slot, false);
            return adopted;
        }
    }
    return Status<Error>::Ok();
}

// Releases the surface and its waitable object. The caller has released the
// images.
void ReleaseSurface(D3D12SwapChainSlot& slot) noexcept
{
    if (slot.latencyWaitable != nullptr)
    {
        CloseHandle(slot.latencyWaitable);
        slot.latencyWaitable = nullptr;
    }
    if (slot.swapChain != nullptr)
    {
        slot.swapChain->Release();
        slot.swapChain = nullptr;
    }
}

}  // namespace

D3D12SwapChainSlot* Resolve(D3D12Device& device, SwapChainHandle handle) noexcept
{
    if (!handle.IsValid() || handle.index >= device.swapChains.Size())
    {
        return nullptr;
    }
    D3D12SwapChainSlot& slot = device.swapChains[handle.index];
    return slot.alive && slot.generation == handle.generation ? &slot : nullptr;
}

namespace
{

Status<Error> AcquireNextImage(void* internal, SwapChainFrame* out) noexcept
{
    if (internal == nullptr || out == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument,
                           "d3d12 backend: acquiring an image needs a swapchain and an output");
    }
    auto& slot = *static_cast<D3D12SwapChainSlot*>(internal);
    auto& device = *static_cast<D3D12Device*>(slot.device);
    const Status<Error> healthy = DeviceLostStatus(device);
    if (!healthy)
    {
        return healthy;
    }
    const std::lock_guard<std::mutex> lock(device.mutex);
    if (slot.swapChain == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is released");
    }
    if (slot.acquired)
    {
        return StatusError(ErrorCode::AlreadyExists, "d3d12 backend: an image is already acquired");
    }
    const u32 imageIndex = slot.swapChain->GetCurrentBackBufferIndex();
    if (imageIndex >= slot.imageCount)
    {
        return StatusError(ErrorCode::Internal,
                           "d3d12 backend: surface reported an image outside the ring");
    }
    SwapChainFrame frame{};
    frame.valid = true;
    frame.imageIndex = imageIndex;
    frame.texture = slot.textures[imageIndex];
    frame.view = slot.views[imageIndex];
    slot.acquired = true;
    slot.currentImage = imageIndex;
    *out = frame;
    return Status<Error>::Ok();
}

Status<Error> Present(void* internal) noexcept
{
    if (internal == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is null");
    }
    auto& slot = *static_cast<D3D12SwapChainSlot*>(internal);
    auto& device = *static_cast<D3D12Device*>(slot.device);
    const Status<Error> healthy = DeviceLostStatus(device);
    if (!healthy)
    {
        return healthy;
    }
    const std::lock_guard<std::mutex> lock(device.mutex);
    if (slot.swapChain == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is released");
    }
    if (!slot.acquired)
    {
        return StatusError(ErrorCode::InvalidArgument,
                           "d3d12 backend: nothing is acquired to present");
    }

    // Fifo waits for the display; the other two hand the frame over as soon as
    // the queue is done with it. Without the tearing flag a flip-model present
    // with sync interval 0 never tears: the compositor (or the display's flip
    // queue) still shows whole frames, the newest one at each refresh.
    const UINT syncInterval = slot.presentMode == PresentMode::Fifo ? 1U : 0U;
    const UINT flags = slot.allowsTearing && slot.presentMode == PresentMode::Immediate
                           ? DXGI_PRESENT_ALLOW_TEARING
                           : 0U;
    const HRESULT presented = slot.swapChain->Present(syncInterval, flags);
    if (presented == DXGI_ERROR_WAS_STILL_DRAWING)
    {
        // The frame was not queued; the caller retries once the GPU catches up.
        return StatusError(ErrorCode::NotFound,
                           "d3d12 backend: the surface is still drawing the last frame");
    }
    if (FAILED(presented))
    {
        const Status<Error> lost = DetectDeviceLost(device, presented);
        if (!lost)
        {
            return lost;
        }
        return StatusError(ErrorCode::NotFound, "d3d12 backend: present failed");
    }

    D3D12TextureSlot* texture = Resolve(device, slot.textures[slot.currentImage]);
    if (texture != nullptr)
    {
        texture->states[0] = ResourceState::Present;
        texture->native[0] = D3D12_RESOURCE_STATE_PRESENT;
    }
    // A minimised or hidden window accepts the frame and shows nothing.
    slot.occluded = presented == DXGI_STATUS_OCCLUDED;
    slot.acquired = false;
    slot.waitHeld = false;
    ++slot.presents;
    return Status<Error>::Ok();
}

Status<Error> Resize(void* internal, u32 width, u32 height) noexcept
{
    if (internal == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is null");
    }
    if (width == 0 || height == 0)
    {
        return StatusError(ErrorCode::OutOfRange,
                           "d3d12 backend: swapchain extent must be non-zero");
    }
    auto& slot = *static_cast<D3D12SwapChainSlot*>(internal);
    auto& device = *static_cast<D3D12Device*>(slot.device);
    const Status<Error> healthy = DeviceLostStatus(device);
    if (!healthy)
    {
        return healthy;
    }
    const std::lock_guard<std::mutex> lock(device.mutex);
    if (slot.swapChain == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is released");
    }
    if (width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
    {
        return StatusError(ErrorCode::OutOfRange,
                           "d3d12 backend: swapchain extent exceeds the texture limit");
    }

    // The image entries stay reserved: the new images take the same table
    // slots and render-target descriptors.
    ReleaseImages(device, slot, false);
    // ResizeBuffers must see the creation flags again (the frame-latency
    // waitable flag cannot be added or removed by a resize).
    if (FAILED(slot.swapChain->ResizeBuffers(slot.imageCount, width, height,
                                             SwapChainBufferFormat(slot.format), slot.flags)))
    {
        return StatusError(ErrorCode::Internal, "d3d12 backend: swapchain resize failed");
    }
    slot.width = width;
    slot.height = height;
    slot.acquired = false;
    slot.currentImage = 0;
    return CreateImages(device, slot);
}

SwapChainInfo Info(const void* internal) noexcept
{
    if (internal == nullptr)
    {
        return SwapChainInfo{};
    }
    const auto& slot = *static_cast<const D3D12SwapChainSlot*>(internal);
    if (!slot.alive)
    {
        return SwapChainInfo{};
    }
    SwapChainInfo info{};
    info.valid = true;
    info.format = slot.format;
    info.width = slot.width;
    info.height = slot.height;
    info.imageCount = slot.imageCount;
    info.currentImage = slot.currentImage;
    info.presentMode = slot.presentMode;
    info.acquired = slot.acquired;
    info.maxFrameLatency = slot.maxFrameLatency;
    info.presentCount = slot.presents;
    info.occluded = slot.occluded;
    return info;
}

// Waits on the frame-latency waitable object, which DXGI signals each time the
// present queue has room for another frame. The wait runs without the device
// lock so every other thread keeps using the device; the caller must not
// destroy or resize the swapchain while a wait on it is in progress (the same
// external synchronization every swapchain call needs).
Status<Error> WaitForNextFrame(void* internal, u64 timeoutNanoseconds) noexcept
{
    if (internal == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is null");
    }
    auto& slot = *static_cast<D3D12SwapChainSlot*>(internal);
    auto& device = *static_cast<D3D12Device*>(slot.device);
    const Status<Error> healthy = DeviceLostStatus(device);
    if (!healthy)
    {
        return healthy;
    }
    HANDLE waitable = nullptr;
    {
        const std::lock_guard<std::mutex> lock(device.mutex);
        if (slot.swapChain == nullptr)
        {
            return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is released");
        }
        if (slot.latencyWaitable == nullptr)
        {
            return StatusError(ErrorCode::Unsupported,
                               "d3d12 backend: the swapchain was created without a frame latency");
        }
        if (slot.waitHeld)
        {
            // The frame an earlier wait returned has not been presented yet.
            return Status<Error>::Ok();
        }
        waitable = slot.latencyWaitable;
    }
    const DWORD result =
        WaitForSingleObjectEx(waitable, WaitMilliseconds(timeoutNanoseconds), FALSE);
    if (result == WAIT_TIMEOUT)
    {
        return StatusError(ErrorCode::Busy,
                           "d3d12 backend: the swapchain did not accept a frame in time");
    }
    if (result != WAIT_OBJECT_0)
    {
        return StatusError(ErrorCode::Internal, "d3d12 backend: waiting for the swapchain failed");
    }
    const std::lock_guard<std::mutex> lock(device.mutex);
    slot.waitHeld = true;
    return Status<Error>::Ok();
}

Status<Error> SetMaximumFrameLatency(void* internal, u32 frames) noexcept
{
    if (internal == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is null");
    }
    if (frames == 0 || frames > kMaxFrameLatency)
    {
        return StatusError(ErrorCode::OutOfRange,
                           "d3d12 backend: a frame latency is 1 to kMaxFrameLatency");
    }
    auto& slot = *static_cast<D3D12SwapChainSlot*>(internal);
    auto& device = *static_cast<D3D12Device*>(slot.device);
    const std::lock_guard<std::mutex> lock(device.mutex);
    if (slot.swapChain == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: swapchain is released");
    }
    if (slot.latencyWaitable == nullptr)
    {
        return StatusError(ErrorCode::Unsupported,
                           "d3d12 backend: the swapchain was created without a frame latency");
    }
    if (frames == slot.maxFrameLatency)
    {
        return Status<Error>::Ok();
    }
    if (FAILED(slot.swapChain->SetMaximumFrameLatency(frames)))
    {
        return StatusError(ErrorCode::Internal,
                           "d3d12 backend: the frame latency could not be set");
    }
    slot.maxFrameLatency = frames;
    return Status<Error>::Ok();
}

[[nodiscard]] const SwapChainInterface* BuildSwapChainInterface() noexcept
{
    static const SwapChainInterface interface = []() noexcept
    {
        SwapChainInterface value{};
        value.acquireNextImage = &AcquireNextImage;
        value.present = &Present;
        value.resize = &Resize;
        value.info = &Info;
        value.waitForNextFrame = &WaitForNextFrame;
        value.setMaximumFrameLatency = &SetMaximumFrameLatency;
        return value;
    }();
    return &interface;
}

}  // namespace

Status<Error> D3D12CreateSwapChain(void* internal, const SwapChainDesc& desc, SwapChainHandle* out,
                                   SwapChainCreation* creation) noexcept
{
    if (internal == nullptr || out == nullptr || creation == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument,
                           "d3d12 backend: swapchain creation needs a device, an output, and a "
                           "table");
    }
    const Status<Error> validated = ValidateSwapChainDesc(desc);
    if (!validated)
    {
        return validated;
    }
    if (desc.imageCount < kMinSwapChainImages || desc.imageCount > kMaxSwapChainImages)
    {
        return StatusError(ErrorCode::OutOfRange,
                           "d3d12 backend: swapchain image count is outside 2..4");
    }
    if (desc.surface.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.surface.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
    {
        return StatusError(ErrorCode::OutOfRange,
                           "d3d12 backend: swapchain extent exceeds the texture limit");
    }

    auto& device = *static_cast<D3D12Device*>(internal);
    const Status<Error> healthy = DeviceLostStatus(device);
    if (!healthy)
    {
        return healthy;
    }
    const std::lock_guard<std::mutex> lock(device.mutex);
    if (device.queues[static_cast<u32>(QueueKind::Graphics)].queue == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument,
                           "d3d12 backend: presenting needs the graphics queue");
    }
    // The slot table never grows past its first reservation: each swapchain's
    // interface keeps a pointer into it.
    u32 index = kInvalidHandleIndex;
    if (device.freeSwapChainSlots.Size() == 0)
    {
        if (device.swapChains.Size() >= kMaxSwapChainsPerDevice)
        {
            return StatusError(ErrorCode::OutOfRange,
                               "d3d12 backend: a device holds at most 16 swapchains");
        }
        if (device.swapChains.Capacity() < kMaxSwapChainsPerDevice &&
            !device.swapChains.TryReserve(kMaxSwapChainsPerDevice))
        {
            return StatusError(ErrorCode::Internal, "d3d12 backend: swapchain table growth failed");
        }
    }

    ComOwner<IDXGIFactory2> factory;
    if (FAILED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory2), factory.PutVoid())) ||
        !factory.IsValid())
    {
        return StatusError(ErrorCode::Internal, "d3d12 backend: DXGI factory creation failed");
    }

    const HWND window = static_cast<HWND>(const_cast<void*>(desc.surface.nativeWindow));
    const DXGI_FORMAT format = SwapChainBufferFormat(desc.format);
    // Tearing is a factory-wide capability and lives on the fifth revision of
    // the factory interface, so it is asked for separately.
    BOOL tearing = FALSE;
    ComOwner<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), factory5.PutVoid())) &&
        factory5.IsValid())
    {
        if (FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing,
                                                 sizeof(tearing))))
        {
            tearing = FALSE;
        }
    }
    const bool allowsTearing = tearing == TRUE;
    if (desc.presentMode == PresentMode::Immediate && !allowsTearing)
    {
        return StatusError(ErrorCode::Unsupported,
                           "d3d12 backend: this adapter cannot present without tearing");
    }

    UINT flags = allowsTearing ? static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0U;
    if (desc.maxFrameLatency > 0)
    {
        flags |= static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    }

    DXGI_SWAP_CHAIN_DESC1 surface{};
    surface.Width = desc.surface.width;
    surface.Height = desc.surface.height;
    surface.Format = format;
    surface.Stereo = FALSE;
    surface.SampleDesc.Count = 1;
    surface.SampleDesc.Quality = 0;
    surface.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    surface.BufferCount = desc.imageCount;
    // While the window has a new size and the images the old one, the last
    // image is stretched over the window rather than leaving a gap.
    surface.Scaling = DXGI_SCALING_STRETCH;
    surface.SwapEffect = ToSwapEffect(desc.presentMode);
    // A flip-model swapchain cannot use a window's alpha, so the surface is
    // opaque and the window compositor is not asked to blend it.
    surface.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    surface.Flags = flags;

    ComOwner<IDXGISwapChain1> created;
    IDXGISwapChain1* createdPointer = nullptr;
    const HRESULT result =
        factory->CreateSwapChainForHwnd(device.queues[static_cast<u32>(QueueKind::Graphics)].queue,
                                        window, &surface, nullptr, nullptr, &createdPointer);
    created.Attach(createdPointer);
    if (FAILED(result) || !created.IsValid())
    {
        CG_LOG(Error, Rhi, "d3d12 backend: CreateSwapChainForHwnd failed with HRESULT 0x%08lX",
               static_cast<unsigned long>(result));
        return StatusError(ErrorCode::Internal, "d3d12 backend: swapchain creation failed");
    }
    // Alt+Enter and display-mode changes belong to the application's window
    // policy, not to the renderer. Without DXGI_MWA_NO_WINDOW_CHANGES DXGI
    // watches the window's message queue and may send messages to the window's
    // thread from inside a present, which can deadlock a renderer that presents
    // from another thread while the window's thread waits for it.
    (void)factory->MakeWindowAssociation(window,
                                         DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

    ComOwner<IDXGISwapChain3> swapChain;
    if (FAILED(created->QueryInterface(__uuidof(IDXGISwapChain3), swapChain.PutVoid())) ||
        !swapChain.IsValid())
    {
        return StatusError(ErrorCode::Unsupported,
                           "d3d12 backend: swapchain does not implement IDXGISwapChain3");
    }

    HANDLE waitable = nullptr;
    if (desc.maxFrameLatency > 0)
    {
        if (FAILED(swapChain->SetMaximumFrameLatency(desc.maxFrameLatency)))
        {
            return StatusError(ErrorCode::Internal,
                               "d3d12 backend: the swapchain frame latency could not be set");
        }
        waitable = swapChain->GetFrameLatencyWaitableObject();
        if (waitable == nullptr)
        {
            return StatusError(ErrorCode::Internal,
                               "d3d12 backend: the swapchain has no frame-latency waitable object");
        }
    }

    if (device.freeSwapChainSlots.Size() > 0)
    {
        index = device.freeSwapChainSlots[device.freeSwapChainSlots.Size() - 1];
        (void)device.freeSwapChainSlots.TryResize(device.freeSwapChainSlots.Size() - 1);
    }
    else
    {
        if (!device.swapChains.TryPushBack(D3D12SwapChainSlot{}))
        {
            if (waitable != nullptr)
            {
                CloseHandle(waitable);
            }
            return StatusError(ErrorCode::Internal, "d3d12 backend: swapchain table growth failed");
        }
        index = static_cast<u32>(device.swapChains.Size() - 1);
    }

    // A reused slot keeps its render-target descriptors; everything else
    // starts over.
    D3D12SwapChainSlot& slot = device.swapChains[index];
    slot.generation = NextGeneration(slot.generation);
    slot.alive = true;
    slot.device = &device;
    slot.swapChain = swapChain.Get();
    (void)slot.swapChain->AddRef();
    slot.format = desc.format;
    slot.width = desc.surface.width;
    slot.height = desc.surface.height;
    slot.imageCount = desc.imageCount;
    slot.presentMode = desc.presentMode;
    slot.allowsTearing = allowsTearing;
    slot.flags = flags;
    slot.label = desc.label;
    slot.maxFrameLatency = desc.maxFrameLatency;
    slot.latencyWaitable = waitable;
    slot.waitHeld = false;
    slot.occluded = false;
    slot.acquired = false;
    slot.currentImage = 0;
    slot.presents = 0;
    for (u32 image = 0; image < kMaxSwapChainImages; ++image)
    {
        slot.textures[image] = TextureHandle{};
        slot.views[image] = TextureViewHandle{};
        slot.hasImageSlots[image] = false;
    }

    const Status<Error> images = CreateImages(device, slot);
    if (!images)
    {
        ReleaseImages(device, slot, true);
        ReleaseSurface(slot);
        slot.alive = false;
        slot.generation = NextGeneration(slot.generation);
        (void)device.freeSwapChainSlots.TryPushBack(index);
        return images;
    }

    SwapChainHandle handle;
    handle.index = index;
    handle.generation = slot.generation;
    *out = handle;
    creation->interface = BuildSwapChainInterface();
    creation->internal = &slot;
    return Status<Error>::Ok();
}

Status<Error> D3D12DestroySwapChain(void* internal, SwapChainHandle handle) noexcept
{
    if (internal == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument, "d3d12 backend: device is null");
    }
    auto& device = *static_cast<D3D12Device*>(internal);
    const std::lock_guard<std::mutex> lock(device.mutex);
    D3D12SwapChainSlot* slot = Resolve(device, handle);
    if (slot == nullptr)
    {
        return StatusError(ErrorCode::InvalidArgument,
                           "d3d12 backend: swapchain handle is stale or invalid");
    }
    ReleaseImages(device, *slot, true);
    ReleaseSurface(*slot);
    slot->alive = false;
    slot->acquired = false;
    slot->waitHeld = false;
    slot->generation = NextGeneration(slot->generation);
    if (!device.freeSwapChainSlots.TryPushBack(handle.index))
    {
        return StatusError(ErrorCode::Internal, "d3d12 backend: swapchain free list growth failed");
    }
    return Status<Error>::Ok();
}

void ReleaseSwapChains(D3D12Device& device) noexcept
{
    for (u32 index = 0; index < device.swapChains.Size(); ++index)
    {
        D3D12SwapChainSlot& slot = device.swapChains[index];
        ReleaseImages(device, slot, false);
        ReleaseSurface(slot);
        slot.alive = false;
    }
}

}  // namespace cyber::rhi::detail

#endif
