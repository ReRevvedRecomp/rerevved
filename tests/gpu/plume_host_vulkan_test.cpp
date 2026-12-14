// Cases for PlumeHost on Vulkan: device creation with named refusals, the checked swap chain resize, presented frames whose
// cleared colour is read back, frames in flight across a resize and a teardown, the present mode of a host created without
// vsync, the pipeline cache file, and the D3D12 default of the same calls. A machine without the Vulkan loader skips the
// Vulkan cases. A machine with the loader must create the host, or, when no driver sits behind it, refuse by name.

#include "native_plume_backend_probe.h"
#include "native_recording_vulkan_helpers.h"

#include "gpu/present/plume_host.h"
#include "gpu/present/vulkan_pipeline_cache.h"

#include "directory_removal.hpp"

#include <Windows.h>
#include <plume_vulkan.h>

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using namespace rerevved::gpu;
namespace vkb = rerevved::tests::vulkan_bench;

namespace
{

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcW(window, message, wParam, lParam);
}

// A top-level window that is never shown.
class HiddenWindow
{
public:
    HiddenWindow(std::uint32_t clientWidth, std::uint32_t clientHeight)
    {
        const wchar_t* className = L"RerevvedPlumeHostVulkanTest";
        WNDCLASSEXW    windowClass{};
        windowClass.cbSize        = sizeof(windowClass);
        windowClass.lpfnWndProc   = windowProc;
        windowClass.hInstance     = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = className;
        REQUIRE((RegisterClassExW(&windowClass) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS));
        RECT rect{ 0, 0, static_cast<LONG>(clientWidth), static_cast<LONG>(clientHeight) };
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
        window_ = CreateWindowExW(0, className, L"ReRevved plume host test", WS_OVERLAPPEDWINDOW, 0, 0, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, windowClass.hInstance, nullptr);
        REQUIRE(window_ != nullptr);
    }

    ~HiddenWindow()
    {
        if (window_)
            DestroyWindow(window_);
    }

    HiddenWindow(const HiddenWindow&)            = delete;
    HiddenWindow& operator=(const HiddenWindow&) = delete;

    HWND Handle() const
    {
        return window_;
    }

    SurfaceExtent Client() const
    {
        RECT client{};
        GetClientRect(window_, &client);
        return { static_cast<std::uint32_t>(client.right - client.left), static_cast<std::uint32_t>(client.bottom - client.top) };
    }

    SurfaceExtent Resize(std::uint32_t clientWidth, std::uint32_t clientHeight)
    {
        RECT rect{ 0, 0, static_cast<LONG>(clientWidth), static_cast<LONG>(clientHeight) };
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(window_, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return Client();
    }

private:
    HWND window_ = nullptr;
};

// Runs a Vulkan case's body. Without the loader the case skips. With the loader but no driver behind it, host creation must
// refuse by name; with a driver, the body runs and creation must succeed.
template <typename Body>
void WithVulkan(Body&& body)
{
    if (!vkb::RuntimePresent())
    {
        std::cout << "no Vulkan loader on this machine; skipped\n";
        return;
    }
    if (!rerevved::tests::plume_probe::VulkanPresent())
    {
        HiddenWindow      window(128, 96);
        PlumeHost::Config config;
        config.nativeWindow = window.Handle();
        std::string error;
        INFO("a loader without a device must refuse by name");
        CHECK(PlumeHost::Create(config, error, PlumeApi::Vulkan) == nullptr);
        CHECK(error.find("Vulkan") != std::string::npos);
        return;
    }
    body();
}

void RequireOk(const HostResult& result)
{
    INFO(result.operation << " status " << static_cast<int>(result.status) << " native code " << result.nativeCode);
    REQUIRE(result.Ok());
}

struct Color
{
    float r, g, b, a;
};

constexpr Color kCleared{ 0.2F, 0.4F, 0.6F, 1.0F };

// The bytes the clear produces, with a tolerance of one for the conversion.
bool IsCleared(const std::vector<std::uint8_t>& texels, std::size_t pixelCount)
{
    const std::uint8_t expected[4] = { 51, 102, 153, 255 };
    if (texels.size() < pixelCount * 4)
        return false;
    for (std::size_t pixel = 0; pixel < pixelCount; ++pixel)
        for (std::size_t channel = 0; channel < 4; ++channel)
            if (std::abs(static_cast<int>(texels[pixel * 4 + channel]) - static_cast<int>(expected[channel])) > 1)
                return false;
    return true;
}

// An offscreen render target the host test clears and reads back. A swap chain image is not read: the swap chain is created
// clipped, so a window that was never shown may return undefined texels, and transfer source usage is optional.
struct Offscreen
{
    static constexpr std::uint32_t kSize = 64; // 64 * 4 bytes is one 256 byte row

    std::unique_ptr<plume::RenderTexture>     texture;
    std::unique_ptr<plume::RenderFramebuffer> framebuffer;
    std::unique_ptr<plume::RenderBuffer>      readback;
};

Offscreen MakeOffscreen(PlumeHost& host)
{
    Offscreen target;
    target.texture = host.Device().createTexture(plume::RenderTextureDesc::ColorTarget(Offscreen::kSize, Offscreen::kSize, plume::RenderFormat::R8G8B8A8_UNORM));
    REQUIRE(target.texture);
    const plume::RenderTexture*  color = target.texture.get();
    plume::RenderFramebufferDesc desc;
    desc.colorAttachments      = &color;
    desc.colorAttachmentsCount = 1;
    target.framebuffer         = host.Device().createFramebuffer(desc);
    REQUIRE(target.framebuffer);
    REQUIRE(target.framebuffer->isValid());
    target.readback = host.Device().createBuffer(plume::RenderBufferDesc::ReadbackBuffer(std::uint64_t(Offscreen::kSize) * Offscreen::kSize * 4));
    REQUIRE(target.readback);
    return target;
}

// Acquires a backbuffer, clears it, presents it, and in the same submission clears and copies out the offscreen target when
// there is one. Nothing is drained; the caller waits.
HostResult RecordAndPresent(PlumeHost& host, std::size_t slot, OperationDeadline& deadline, std::uint32_t index, Color color, Offscreen* offscreen = nullptr)
{
    if (auto begun = host.BeginSlot(slot, deadline); !begun.Ok())
        return begun;
    auto& list = host.SlotList(slot);
    if (offscreen)
    {
        list.barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(offscreen->texture.get(), plume::RenderTextureLayout::COLOR_WRITE));
        list.setFramebuffer(offscreen->framebuffer.get());
        list.clearColor(0, plume::RenderColor(color.r, color.g, color.b, color.a));
        list.barriers(plume::RenderBarrierStage::COPY, plume::RenderTextureBarrier(offscreen->texture.get(), plume::RenderTextureLayout::COPY_SOURCE));
        list.copyTextureRegion(plume::RenderTextureCopyLocation::PlacedFootprint(offscreen->readback.get(), plume::RenderFormat::R8G8B8A8_UNORM, Offscreen::kSize, Offscreen::kSize, 1, Offscreen::kSize), plume::RenderTextureCopyLocation::Subresource(offscreen->texture.get()), 0, 0, 0);
        if (host.Backend() == NativeGraphicsBackend::Vulkan)
            REQUIRE(vkb::RecordHostReadBarrier(list, *offscreen->readback));
    }
    // The swap chain image is cleared and presented. The host acquire names the color attachment output stage as the source of
    // its first barrier, which is the stage the submission waits for the acquire at.
    auto* backbuffer = host.SwapChain().getTexture(index);
    list.barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(backbuffer, plume::RenderTextureLayout::COLOR_WRITE));
    list.setFramebuffer(host.Framebuffer(index));
    list.clearColor(0, plume::RenderColor(color.r, color.g, color.b, color.a));
    list.barriers(plume::RenderBarrierStage::NONE, plume::RenderTextureBarrier(backbuffer, plume::RenderTextureLayout::PRESENT));
    if (auto submitted = host.SubmitSlot(slot, host.AcquireSemaphore(), host.ReleaseSemaphore(index)); !submitted.Ok())
        return submitted;
    return host.Present(index);
}

HostResult SubmitClearedFrame(PlumeHost& host, std::size_t slot, OperationDeadline& deadline, Color color, Offscreen* offscreen = nullptr)
{
    std::uint32_t index = ~0U;
    if (auto acquired = host.AcquireBackbuffer(index, deadline); !acquired.Ok())
        return acquired;
    return RecordAndPresent(host, slot, deadline, index, color, offscreen);
}

// Whether the surface lets the swap chain images be copied from, as the Vulkan surface capabilities report it.
bool SurfaceSupportsTransferSource(PlumeHost& host)
{
    auto&                    device = static_cast<plume::VulkanDevice&>(host.Device());
    auto&                    chain  = static_cast<plume::VulkanSwapChain&>(host.SwapChain());
    VkSurfaceCapabilitiesKHR capabilities{};
    REQUIRE(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device.physicalDevice, chain.surface, &capabilities) == VK_SUCCESS);
    return (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
}

// One frame, drained, whose cleared colour is read back from the offscreen target. The swap chain image is not read: it is
// created clipped, so the specification lets every texel of a window that was never shown be undefined, and showing a
// window on the desktop is not done here. The swap chain clear is therefore not verified by these cases.
void PresentAndCheckClear(PlumeHost& host)
{
    auto offscreen = MakeOffscreen(host);
    auto deadline  = OperationDeadline::After(10s);
    RequireOk(SubmitClearedFrame(host, 0, deadline, kCleared, &offscreen));
    RequireOk(host.Drain(deadline));
    REQUIRE(host.Health() == HostHealth::Healthy);
    std::vector<std::uint8_t> texels(std::size_t(Offscreen::kSize) * Offscreen::kSize * 4);
    const void*               mapped = offscreen.readback->map();
    REQUIRE(mapped);
    REQUIRE(offscreen.readback->invalidateMappedRange());
    std::memcpy(texels.data(), mapped, texels.size());
    offscreen.readback->unmap();
    INFO("first texel " << int(texels[0]) << " " << int(texels[1]) << " " << int(texels[2]) << " " << int(texels[3]));
    CHECK(IsCleared(texels, std::size_t(Offscreen::kSize) * Offscreen::kSize));
}

std::unique_ptr<PlumeHost> CreateVulkanHost(HiddenWindow& window, PlumeHost::Config config = {})
{
    config.nativeWindow = window.Handle();
    std::string error;
    auto        host = PlumeHost::Create(config, error, PlumeApi::Vulkan);
    INFO(error);
    REQUIRE(host);
    CHECK(error.empty());
    return host;
}

} // namespace

TEST_CASE("plume_host_vulkan_api_version_refusal", "[ctest][plume-host]")
{
    CHECK(VulkanApiVersionRefusal(VK_API_VERSION_1_2).empty());
    CHECK(VulkanApiVersionRefusal(VK_API_VERSION_1_3).empty());
    CHECK(VulkanApiVersionRefusal(VK_MAKE_API_VERSION(0, 1, 2, 198)).empty());
    CHECK(VulkanApiVersionRefusal(VK_API_VERSION_1_1) == "the Vulkan device reports API version 1.1, below the 1.2 the SPIR-V shaders need");
    CHECK(VulkanApiVersionRefusal(VK_API_VERSION_1_0).find("1.0") != std::string::npos);
}

TEST_CASE("plume_host_executor_features", "[ctest][plume-host]")
{
    plume::RenderDeviceCapabilities nothing;
    REQUIRE(FirstMissingExecutorFeature(nothing) != nullptr);
    CHECK(std::string(FirstMissingExecutorFeature(nothing)) == "sample mask");

    plume::RenderDeviceCapabilities all;
    all.sampleMaskSupported     = true;
    all.dynamicBlendConstants   = true;
    all.dynamicStencilReference = true;
    all.samplerBorderColor      = true;
    all.mappedRangeFlush        = true;
    all.checkedSwapChainResize  = true;
    all.deviceLostReporting     = true;
    CHECK(FirstMissingExecutorFeature(all) == nullptr);

    // Each need is named when it alone is missing.
    all.checkedSwapChainResize = false;
    REQUIRE(FirstMissingExecutorFeature(all) != nullptr);
    CHECK(std::string(FirstMissingExecutorFeature(all)) == plume::RenderFeatureName(plume::RenderFeature::CHECKED_SWAP_CHAIN_RESIZE));
}

TEST_CASE("plume_host_vulkan_frame", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            HiddenWindow window(128, 96);
            auto         host = CreateVulkanHost(window);
            CHECK(host->NativeDevice() == nullptr);
            CHECK(host->GraphicsDevice().device == nullptr);
            CHECK(host->Backend() == NativeGraphicsBackend::Vulkan);
            CHECK(host->GraphicsDevice().backend == NativeGraphicsBackend::Vulkan);
            CHECK(host->GraphicsDevice().plumeDevice == &host->Device());
            CHECK(host->PresentInterval() == 0);
            CHECK(FirstMissingExecutorFeature(host->Device().getCapabilities()) == nullptr);
            CHECK(host->Health() == HostHealth::Healthy);
            CHECK_FALSE(host->PollDeviceLost());
            CHECK_FALSE(host->TransferSourceGranted()); // not asked for

            // Creation already resized the swap chain through the checked path.
            const auto original = window.Client();
            REQUIRE_FALSE(host->SwapChain().isEmpty());
            CHECK(host->SwapChain().getWidth() == original.width);
            CHECK(host->SwapChain().getHeight() == original.height);
            for (std::uint32_t index = 0; index < host->SwapChain().getTextureCount(); ++index)
            {
                CHECK(host->Framebuffer(index) != nullptr);
                CHECK(host->ReleaseSemaphore(index) != nullptr);
            }
            CHECK(host->AcquireSemaphore() != nullptr);

            PresentAndCheckClear(*host);

            // Resizing the window and then the swap chain follows the client area; 192 keeps the readback rows aligned.
            const auto grown = window.Resize(192, 120);
            REQUIRE((grown.width == 192 && grown.height == 120));
            auto          deadline = OperationDeadline::After(10s);
            SurfaceExtent actual;
            bool          performed = false;
            RequireOk(host->ResizeSwapChain(deadline, actual, performed));
            CHECK(performed);
            CHECK(actual == grown);
            for (std::uint32_t index = 0; index < host->SwapChain().getTextureCount(); ++index)
            {
                CHECK(host->Framebuffer(index) != nullptr);
                CHECK(host->ReleaseSemaphore(index) != nullptr);
            }
            PresentAndCheckClear(*host);

            // An empty client area performs nothing and stays healthy.
            if (const auto empty = window.Resize(0, 0); empty.width == 0 || empty.height == 0)
            {
                deadline  = OperationDeadline::After(10s);
                performed = true;
                RequireOk(host->ResizeSwapChain(deadline, actual, performed));
                CHECK_FALSE(performed);
                CHECK(host->Health() == HostHealth::Healthy);
                window.Resize(grown.width, grown.height);
                deadline = OperationDeadline::After(10s);
                RequireOk(host->ResizeSwapChain(deadline, actual, performed));
                CHECK(performed);
                PresentAndCheckClear(*host);
            }
        });
}

TEST_CASE("plume_host_vulkan_in_flight", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            HiddenWindow      window(128, 96);
            PlumeHost::Config config;
            config.maxFrameLatency = 2;
            config.workSlots       = 3;
            auto host              = CreateVulkanHost(window, config);

            // More frames than acquire semaphores or slots, never drained: each acquire must find a semaphore whose last
            // submission has completed.
            auto deadline = OperationDeadline::After(30s);
            for (std::size_t frame = 0; frame < 12; ++frame)
            {
                const float level = static_cast<float>(frame) / 12.0F;
                RequireOk(SubmitClearedFrame(*host, frame % config.workSlots, deadline, { level, 0.5F, 1.0F - level, 1.0F }));
            }
            CHECK(host->Health() == HostHealth::Healthy);

            // The resize retires the frames still in flight, then the presentation engine, before rebuilding.
            window.Resize(192, 120);
            SurfaceExtent actual;
            bool          performed = false;
            RequireOk(host->ResizeSwapChain(deadline, actual, performed));
            CHECK(performed);
            CHECK(host->Health() == HostHealth::Healthy);
            for (std::size_t frame = 0; frame < 8; ++frame)
                RequireOk(SubmitClearedFrame(*host, frame % config.workSlots, deadline, kCleared));

            // Teardown with frames in flight and nothing drained.
            host.reset();
        });
}

TEST_CASE("plume_host_vulkan_resize_refused_recording", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            HiddenWindow window(128, 96);
            auto         host     = CreateVulkanHost(window);
            auto         deadline = OperationDeadline::After(30s);
            // A slot is recording a frame: a resize is refused, by name and without failing the host.
            std::uint32_t index = ~0U;
            RequireOk(host->AcquireBackbuffer(index, deadline));
            RequireOk(host->BeginSlot(0, deadline));
            auto* backbuffer = host->SwapChain().getTexture(index);
            auto& list       = host->SlotList(0);
            list.barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(backbuffer, plume::RenderTextureLayout::COLOR_WRITE));
            list.setFramebuffer(host->Framebuffer(index));
            list.clearColor(0, plume::RenderColor(kCleared.r, kCleared.g, kCleared.b, kCleared.a));
            list.barriers(plume::RenderBarrierStage::NONE, plume::RenderTextureBarrier(backbuffer, plume::RenderTextureLayout::PRESENT));
            window.Resize(192, 120);
            SurfaceExtent actual;
            bool          performed = true;
            const auto    refused   = host->ResizeSwapChain(deadline, actual, performed);
            INFO(refused.operation);
            CHECK(refused.status == HostStatus::Timeout);
            CHECK(std::string(refused.operation).find("recording") != std::string::npos);
            CHECK_FALSE(performed);
            CHECK(host->Health() == HostHealth::Healthy);
            // The recording is intact: the frame submits and presents, and the resize then goes through.
            RequireOk(host->SubmitSlot(0, host->AcquireSemaphore(), host->ReleaseSemaphore(index)));
            const auto presented = host->Present(index);
            CHECK((presented.Ok() || presented.status == HostStatus::OutOfDate));
            RequireOk(host->Drain(deadline));
            RequireOk(host->ResizeSwapChain(deadline, actual, performed));
            CHECK(performed);
            PresentAndCheckClear(*host);
        });
}

TEST_CASE("plume_host_vulkan_abandoned_acquire", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            HiddenWindow  window(128, 96);
            auto          host        = CreateVulkanHost(window);
            auto          deadline    = OperationDeadline::After(60s);
            const bool    maintenance = host->Device().getCapabilities().swapChainMaintenance;
            std::uint32_t index       = ~0U;
            RequireOk(host->AcquireBackbuffer(index, deadline));
            if (!maintenance)
            {
                // Without VK_EXT_swapchain_maintenance1 an acquired image cannot be given back: abandoning it is terminal.
                std::cout << "no VK_EXT_swapchain_maintenance1: an abandoned acquire is terminal\n";
                const auto stopped = host->AcquireBackbuffer(index, deadline);
                CHECK(stopped.status == HostStatus::Failed);
                CHECK(host->Health() == HostHealth::Failed);
                return;
            }
            // Acquire, abandon, acquire again: each abandoned acquire is consumed and its image released, so the swap chain
            // never runs dry, and a resize after an abandoned acquire goes through.
            for (std::uint32_t cycle = 0; cycle < 16; ++cycle)
            {
                RequireOk(host->AcquireBackbuffer(index, deadline));
                if (cycle % 2)
                {
                    window.Resize(160, 100 + cycle);
                    SurfaceExtent actual;
                    bool          performed = false;
                    RequireOk(host->ResizeSwapChain(deadline, actual, performed));
                    CHECK(performed);
                }
                CHECK(host->Health() == HostHealth::Healthy);
            }
            // An undo attempted with no time left submits nothing: it reports a timeout, keeps the host healthy, and the next
            // acquire with a real deadline undoes the abandoned frame and goes through.
            auto expired = OperationDeadline::After(0ms);
            RequireOk(host->AcquireBackbuffer(index, deadline));
            const auto deferred = host->AcquireBackbuffer(index, expired);
            CHECK(deferred.status == HostStatus::Timeout);
            CHECK(host->Health() == HostHealth::Healthy);
            RequireOk(host->AcquireBackbuffer(index, deadline));
            PresentAndCheckClear(*host);
            // Teardown with one more acquire abandoned.
            RequireOk(host->AcquireBackbuffer(index, deadline));
            host.reset();
        });
}

TEST_CASE("plume_host_vulkan_terminal_abandoned_recording", "[.][renderer-research][native-recording][timeout-300]")
{
    // The one terminal state the public calls reach without fault injection: a frame abandoned after it was recorded. The
    // other terminal causes (a failed acquire, submit, present, fence call or a consume batch that does not complete) need a
    // device that fails on demand, and none can be provoked here.
    WithVulkan(
        []
        {
            HiddenWindow  window(128, 96);
            auto          host     = CreateVulkanHost(window);
            auto          deadline = OperationDeadline::After(30s);
            std::uint32_t index    = ~0U;
            RequireOk(host->AcquireBackbuffer(index, deadline));
            RequireOk(host->BeginSlot(0, deadline));
            const auto stopped = host->AcquireBackbuffer(index, deadline);
            INFO(stopped.operation);
            CHECK(stopped.status == HostStatus::Failed);
            CHECK(std::string(stopped.operation).find("abandoned") != std::string::npos);
            CHECK(host->Health() == HostHealth::Failed);
            CHECK(host->RetainsOwnership());
            // Every later call returns the same failure.
            const auto later = host->BeginSlot(1, deadline);
            CHECK(later.status == HostStatus::Failed);
            CHECK(std::string(later.operation).find("abandoned") != std::string::npos);
            SurfaceExtent actual;
            bool          performed = true;
            CHECK(host->ResizeSwapChain(deadline, actual, performed).status == HostStatus::Failed);
            CHECK_FALSE(performed);
            // Teardown leaves the Vulkan stack alone, with one message on stderr.
            host.reset();
        });
}

TEST_CASE("plume_host_vulkan_drain_abandoned_recording", "[.][renderer-research][native-recording][timeout-300]")
{
    // A presenter that fails while recording notes the failure and leaves the frame: the image stays acquired and the slot
    // recording. The drain that shutdown makes next is terminal under the named cause, waits for nothing and reports that the
    // host keeps its owners, with or without an earlier present still pending.
    WithVulkan(
        []
        {
            const auto abandon = [](bool earlierPresent)
            {
                INFO("earlier present " << earlierPresent);
                HiddenWindow  window(128, 96);
                auto          host     = CreateVulkanHost(window);
                auto          deadline = OperationDeadline::After(30s);
                std::uint32_t index    = ~0U;
                if (earlierPresent)
                    RequireOk(SubmitClearedFrame(*host, 0, deadline, kCleared));
                RequireOk(host->AcquireBackbuffer(index, deadline));
                RequireOk(host->BeginSlot(1, deadline));
                host->NoteFailed();
                const auto drained = host->Drain(deadline);
                INFO(drained.operation);
                CHECK(drained.status == HostStatus::Failed);
                CHECK(std::string(drained.operation).find("abandoned") != std::string::npos);
                host->FinalizeDrain(drained.Ok());
                CHECK(host->Health() == HostHealth::Failed);
                CHECK(host->RetainsOwnership());
                CHECK(std::string(host->Drain(deadline).operation) == std::string(drained.operation));
                // Teardown leaves the Vulkan stack alone, with one message on stderr.
                host.reset();
            };
            abandon(false);
            abandon(true);
        });
}

TEST_CASE("plume_host_vulkan_teardown_abandoned_work", "[.][renderer-research][native-recording][timeout-300]")
{
    // Teardown with a frame abandoned after recording, or after submitting without presenting, decides from state: it submits
    // nothing, waits for nothing and destroys nothing, and says so once on stderr.
    WithVulkan(
        []
        {
            HiddenWindow  window(128, 96);
            auto          deadline = OperationDeadline::After(30s);
            std::uint32_t index    = ~0U;
            {
                auto host = CreateVulkanHost(window);
                RequireOk(host->AcquireBackbuffer(index, deadline));
                RequireOk(host->BeginSlot(0, deadline));
                host.reset();
            }
            {
                // A leaked host keeps its window's surface, so each case has its own window.
                HiddenWindow second(128, 96);
                auto         host = CreateVulkanHost(second);
                RequireOk(host->AcquireBackbuffer(index, deadline));
                RequireOk(host->BeginSlot(0, deadline));
                auto* backbuffer = host->SwapChain().getTexture(index);
                auto& list       = host->SlotList(0);
                list.barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(backbuffer, plume::RenderTextureLayout::COLOR_WRITE));
                list.setFramebuffer(host->Framebuffer(index));
                list.clearColor(0, plume::RenderColor(kCleared.r, kCleared.g, kCleared.b, kCleared.a));
                list.barriers(plume::RenderBarrierStage::NONE, plume::RenderTextureBarrier(backbuffer, plume::RenderTextureLayout::PRESENT));
                RequireOk(host->SubmitSlot(0, host->AcquireSemaphore(), host->ReleaseSemaphore(index)));
                CHECK(host->Health() == HostHealth::Healthy);
                host.reset();
            }
        });
}

TEST_CASE("plume_host_vulkan_present_wait_timeout", "[.][renderer-research][native-recording][timeout-300]")
{
    // With the present wait on, a frame-latency wait that outlasts a tiny deadline is a normal Timeout: health is unchanged and
    // a later frame with time to spare succeeds.
    WithVulkan(
        []
        {
            HiddenWindow      window(128, 96);
            PlumeHost::Config config;
            config.maxFrameLatency = 2;
            config.vsync           = true;
            auto host              = CreateVulkanHost(window, config);
            if (!host->Device().getCapabilities().presentWait)
            {
                std::cout << "no present wait: nothing to time out\n";
                return;
            }
            auto deadline = OperationDeadline::After(30s);
            bool timedOut = false;
            for (std::size_t attempt = 0; attempt < 200 && !timedOut; ++attempt)
            {
                for (std::size_t frame = 0; frame < 2; ++frame)
                    RequireOk(SubmitClearedFrame(*host, frame, deadline, kCleared));
                auto          tiny     = OperationDeadline::After(0ms);
                std::uint32_t index    = ~0U;
                const auto    acquired = host->AcquireBackbuffer(index, tiny);
                if (acquired.status == HostStatus::Timeout)
                {
                    timedOut = true;
                    CHECK(host->Health() == HostHealth::Healthy);
                }
                else
                {
                    REQUIRE(acquired.Ok());
                    RequireOk(RecordAndPresent(*host, 2, deadline, index, kCleared));
                }
            }
            // A driver that completes every wait in time never times out; then every frame above succeeded and that is all
            // there is to assert.
            if (!timedOut)
                std::cout << "no present wait timed out: every wait completed in time\n";
            RequireOk(SubmitClearedFrame(*host, 0, deadline, kCleared));
            RequireOk(host->Drain(deadline));
            CHECK(host->Health() == HostHealth::Healthy);
        });
}

TEST_CASE("plume_host_vulkan_note_device_lost", "[.][renderer-research][native-recording][timeout-300]")
{
    // An external device-loss observation stops the host: every guard sees it, the recording is not ended, and a retried call
    // returns the same cause.
    WithVulkan(
        []
        {
            HiddenWindow window(128, 96);
            auto         host     = CreateVulkanHost(window);
            auto         deadline = OperationDeadline::After(30s);
            RequireOk(host->BeginSlot(0, deadline));
            host->NoteDeviceLost();
            CHECK(host->Health() == HostHealth::DeviceLost);
            CHECK(host->RetainsOwnership());
            const auto first = host->SubmitSlot(0, nullptr, nullptr);
            CHECK(first.status == HostStatus::DeviceLost);
            const auto retried = host->SubmitSlot(0, nullptr, nullptr);
            CHECK(retried.status == HostStatus::DeviceLost);
            CHECK(std::string(retried.operation) == std::string(first.operation));
            CHECK(host->BeginSlot(1, deadline).status == HostStatus::DeviceLost);
            CHECK(host->Drain(deadline).status == HostStatus::DeviceLost);
            host.reset();
        });
}

TEST_CASE("plume_host_vulkan_transfer_source", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            HiddenWindow window(128, 96);
            {
                // Not asked for: never granted.
                PlumeHost::Config config;
                config.nativeWindow = window.Handle();
                std::string error;
                auto        host = PlumeHost::Create(config, error, PlumeApi::Vulkan);
                INFO(error);
                REQUIRE(host);
                CHECK_FALSE(host->TransferSourceGranted());
            }
            // Asked for: the grant is exactly what the surface capabilities report.
            PlumeHost::Config asked;
            asked.transferSource = true;
            auto host            = CreateVulkanHost(window, asked);
            CHECK(host->TransferSourceGranted() == SurfaceSupportsTransferSource(*host));
            std::cout << "transfer source granted: " << host->TransferSourceGranted() << "\n";
            PresentAndCheckClear(*host);
        });
}

TEST_CASE("plume_host_vulkan_stale_extent", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            HiddenWindow window(128, 96);
            auto         host     = CreateVulkanHost(window);
            auto         deadline = OperationDeadline::After(30s);
            window.Resize(192, 120);
            // A swap chain that no longer matches its window reports a resize need, never a terminal failure.
            for (std::size_t frame = 0; frame < 6; ++frame)
            {
                const auto result = SubmitClearedFrame(*host, frame % 3, deadline, kCleared);
                INFO(result.operation << " status " << static_cast<int>(result.status) << " native code " << result.nativeCode);
                CHECK((result.Ok() || result.status == HostStatus::OutOfDate));
                CHECK(host->Health() == HostHealth::Healthy);
            }
            SurfaceExtent actual;
            bool          performed = false;
            RequireOk(host->ResizeSwapChain(deadline, actual, performed));
            CHECK(performed);
            PresentAndCheckClear(*host);
        });
}

TEST_CASE("plume_host_vulkan_vsync_off", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            HiddenWindow      window(128, 96);
            PlumeHost::Config config;
            config.vsync = false;
            auto  host   = CreateVulkanHost(window, config);
            auto& chain  = static_cast<plume::VulkanSwapChain&>(host->SwapChain());
            // The first swap chain already uses the requested mode, where the surface offers it.
            CHECK(chain.isVsyncEnabled() == !chain.immediatePresentModeSupported);
            CHECK(chain.createdPresentMode == (chain.immediatePresentModeSupported ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR));
            PresentAndCheckClear(*host);
        });
}

TEST_CASE("plume_host_vulkan_pipeline_cache_file", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            const auto                              folder = std::filesystem::temp_directory_path() / ("rerevved_plume_host_pipeline_cache_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            rerevved::tests::ScopedDirectoryRemoval removal(folder);
            std::filesystem::create_directories(folder);
            const auto path = folder / kVulkanPipelineCacheFileName;
            {
                std::ofstream damaged(path, std::ios::binary);
                damaged << "not a pipeline cache";
            }

            HiddenWindow      window(128, 96);
            PlumeHost::Config config;
            config.pipelineCacheFile = path;
            VulkanPipelineCacheIdentity identity;
            {
                auto host = CreateVulkanHost(window, config);
                INFO("creation drops the damaged file");
                CHECK_FALSE(std::filesystem::exists(path));
                const auto& properties = static_cast<plume::VulkanDevice&>(host->Device()).physicalDeviceProperties;
                identity.vendorId      = properties.vendorID;
                identity.deviceId      = properties.deviceID;
                std::memcpy(identity.uuid.data(), properties.pipelineCacheUUID, identity.uuid.size());
                PresentAndCheckClear(*host);
            }

            INFO("a clean teardown writes a cache for this device");
            const auto saved = LoadVulkanPipelineCacheFile(path, identity);
            REQUIRE(saved.status == VulkanPipelineCacheLoad::Loaded);
            {
                auto                      host = CreateVulkanHost(window, config);
                std::vector<std::uint8_t> data;
                CHECK(host->Device().getPipelineCacheData(data));
                CHECK(data.size() >= 32);
                CHECK(host->Device().seedPipelineCache(saved.data.data(), saved.data.size()));
                PresentAndCheckClear(*host);
            }
            CHECK(LoadVulkanPipelineCacheFile(path, identity).status == VulkanPipelineCacheLoad::Loaded);
        });
}

TEST_CASE("plume_host_vulkan_refusals", "[.][renderer-research][native-recording][timeout-300]")
{
    WithVulkan(
        []
        {
            std::string       error;
            PlumeHost::Config config;
            UNSCOPED_INFO("no window is refused before any device is made");
            CHECK(PlumeHost::Create(config, error, PlumeApi::Vulkan) == nullptr);
            CHECK(error.find("requires a window") != std::string::npos);

            UNSCOPED_INFO("a stale window handle is refused by name, with no half-built host");
            config.nativeWindow = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x10));
            CHECK(PlumeHost::Create(config, error, PlumeApi::Vulkan) == nullptr);
            CHECK(error.find("HWND is invalid") != std::string::npos);

            UNSCOPED_INFO("a window with no client area has no Vulkan swap chain and is refused by name");
            HiddenWindow window(128, 96);
            window.Resize(0, 0);
            if (const auto client = window.Client(); client.width == 0 || client.height == 0)
            {
                config.nativeWindow = window.Handle();
                CHECK(PlumeHost::Create(config, error, PlumeApi::Vulkan) == nullptr);
                CHECK(error.find("Vulkan swap chain") != std::string::npos);
            }
        });
}

TEST_CASE("plume_host_default_api_is_d3d12", "[.][renderer-research][native-recording][timeout-300]")
{
    HiddenWindow      window(128, 96);
    PlumeHost::Config config;
    config.nativeWindow = window.Handle();
    // The two-argument form is every existing caller's call.
    std::string error;
    auto        host = PlumeHost::Create(config, error);
    INFO(error);
    REQUIRE(host);
    CHECK(host->NativeDevice() != nullptr);
    CHECK(host->Backend() == NativeGraphicsBackend::D3D12);
    CHECK(host->GraphicsDevice().device == host->NativeDevice());
    CHECK(host->GraphicsDevice().queue != nullptr);
    CHECK(host->GraphicsDevice().plumeDevice == &host->Device());
    CHECK(host->PresentInterval() == 0);
    CHECK(host->Health() == HostHealth::Healthy);
    CHECK_FALSE(host->TransferSourceGranted());
    PresentAndCheckClear(*host);
    host.reset();

    // A default caller with an invalid window gets the exact string it always got.
    PlumeHost::Config stale;
    stale.nativeWindow = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x10));
    CHECK(PlumeHost::Create(stale, error) == nullptr);
    CHECK(error == "no usable window: the presentation HWND is invalid");

    auto explicitHost = PlumeHost::Create(config, error, PlumeApi::D3D12);
    INFO(error);
    REQUIRE(explicitHost);
    CHECK(explicitHost->Backend() == NativeGraphicsBackend::D3D12);
}
