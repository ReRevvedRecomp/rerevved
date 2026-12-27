#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <plume_render_interface.h>

#include "gpu/d3d12/native_graphics_device.h"
#include "native_presentation.h"

struct ID3D12Device;

namespace rerevved::gpu
{

namespace detail
{

struct PlumeHostTestAccess;

}

struct HostResult
{
    HostStatus   status     = HostStatus::Failed;
    std::int32_t nativeCode = 0;
    const char*  operation  = "";

    bool Ok() const noexcept
    {
        return status == HostStatus::Ok;
    }
};

HostResult MapWaitResult(const plume::RenderWaitResult& result, const char* operation) noexcept;
HostResult MapSubmitResult(const plume::RenderSubmitResult& result, const char* operation) noexcept;
HostResult MapPresentResult(const plume::RenderPresentResult& result, const char* operation) noexcept;

enum class PlumeApi
{
    D3D12,
    Vulkan,
};

const char* FirstMissingExecutorFeature(const plume::RenderDeviceCapabilities& capabilities) noexcept;

// Empty when a Vulkan device's apiVersion is at least 1.2; the SPIR-V shaders are SPIR-V 1.5 for a
// Vulkan 1.2 environment, which a 1.1 device may not load.
std::string VulkanApiVersionRefusal(std::uint32_t apiVersion);

// Plume waits use the shared deadline and never reuse a slot while submission is unproved.
class PlumeHost
{
public:
    struct Config
    {
        void*         nativeWindow    = nullptr;
        std::uint32_t bufferCount     = 2;
        std::uint32_t maxFrameLatency = 2;
        std::uint32_t workSlots       = 3;
        bool          vsync           = true;
        // Vulkan: ask for transfer source usage on the swap chain images. The surface may not grant it;
        // TransferSourceGranted() tells, and a caller copies from an image only when it is true.
        bool                      transferSource = false;
        std::filesystem::path     pipelineCacheFile;
        std::chrono::milliseconds waitCap{ 5000 };
    };

    static std::unique_ptr<PlumeHost> Create(const Config& config, std::string& error, PlumeApi api = PlumeApi::D3D12);
    ~PlumeHost();

    PlumeHost(const PlumeHost&)            = delete;
    PlumeHost& operator=(const PlumeHost&) = delete;

    plume::RenderDevice&       Device() noexcept;
    plume::RenderCommandQueue& Queue() noexcept;
    plume::RenderSwapChain&    SwapChain() noexcept;
    bool                       TransferSourceGranted() const noexcept;
    ID3D12Device*              NativeDevice() const noexcept;
    // The draw producer shares this device and, on Vulkan, the host's queue.
    NativeGraphicsBackend Backend() const noexcept;
    NativeGraphicsDevice  GraphicsDevice() const noexcept;

    plume::RenderFramebuffer*      Framebuffer(std::uint32_t textureIndex) noexcept;
    plume::RenderCommandSemaphore* AcquireSemaphore() noexcept;
    plume::RenderCommandSemaphore* ReleaseSemaphore(std::uint32_t textureIndex) noexcept;

    HostResult                BeginSlot(std::size_t slot, OperationDeadline& deadline);
    plume::RenderCommandList& SlotList(std::size_t slot) noexcept;
    HostResult                SubmitSlot(std::size_t slot, plume::RenderCommandSemaphore* wait, plume::RenderCommandSemaphore* signal);
    HostResult                WaitSlot(std::size_t slot, OperationDeadline& deadline, DeadlinePhase phase);
    bool                      SlotInFlight(std::size_t slot) const noexcept;
    HostResult                Drain(OperationDeadline& deadline);

    HostResult AcquireBackbuffer(std::uint32_t& textureIndex, OperationDeadline& deadline);
    HostResult Present(std::uint32_t textureIndex);
    HostResult ResizeSwapChain(OperationDeadline& deadline, SurfaceExtent& actual, bool& performed);
    // With present wait enabled, Plume presents at interval 0 and the frame-latency wait paces instead.
    std::uint32_t PresentInterval() const noexcept;

    HostHealth Health() const noexcept;
    bool       RetainsOwnership() const noexcept;
    void       FinalizeDrain(bool drained) noexcept;
    void       NoteDeviceLost() noexcept;
    void       NoteUnproved() noexcept;
    void       NoteFailed() noexcept;
    bool       PollDeviceLost() noexcept;

    void InjectFault(HostOperation operation, HostStatus status, std::uint32_t skip = 0) noexcept;

private:
    friend struct detail::PlumeHostTestAccess;
    void beforeResizeForTesting(std::function<void()> callback);
    PlumeHost();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rerevved::gpu
