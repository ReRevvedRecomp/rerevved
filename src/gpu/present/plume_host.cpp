#include "plume_host.h"
#include "vulkan_pipeline_cache.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <utility>

#include <array>
#include <string>

#if defined(_WIN32)
#include <plume_d3d12.h>
#endif
#include <plume_vulkan.h>
#include <rex/logging.h>

#if defined(_WIN32)
namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

} // namespace plume
#endif

namespace rerevved::gpu
{

namespace
{

int healthRank(HostHealth health) noexcept
{
    switch (health)
    {
        case HostHealth::Healthy:
            return 0;
        case HostHealth::Failed:
            return 1;
        case HostHealth::Unproved:
            return 2;
        case HostHealth::DeviceLost:
            return 3;
    }
    return 0;
}

bool windowSet(const plume::RenderWindow& window) noexcept
{
#if defined(_WIN32) || defined(__ANDROID__) || defined(PLUME_SDL_VULKAN_ENABLED)
    return window != nullptr;
#elif defined(__linux__)
    return window.display != nullptr && window.window != 0;
#elif defined(__APPLE__)
    return window.window != nullptr && window.view != nullptr;
#endif
}

bool windowValid(const plume::RenderWindow& window) noexcept
{
#if defined(_WIN32)
    return IsWindow(window) != FALSE;
#else
    return windowSet(window);
#endif
}

std::unique_ptr<plume::RenderInterface> createVulkanInterface(const plume::RenderWindow& window, std::string* refusal)
{
    plume::VulkanInterfaceOptions options;
    options.swapChainMaintenance = true;
#if defined(PLUME_SDL2_VULKAN_ENABLED)
    return plume::CreateVulkanInterface(window, options, refusal);
#else
    (void)window;
    return plume::CreateVulkanInterface(options, refusal);
#endif
}

constexpr std::array kExecutorFeatures = {
    plume::RenderFeature::SAMPLE_MASK,
    plume::RenderFeature::DYNAMIC_BLEND_CONSTANTS,
    plume::RenderFeature::DYNAMIC_STENCIL_REFERENCE,
    plume::RenderFeature::SAMPLER_BORDER_COLOR,
    plume::RenderFeature::MAPPED_RANGE_FLUSH,
    plume::RenderFeature::CHECKED_SWAP_CHAIN_RESIZE,
    plume::RenderFeature::DEVICE_LOST_REPORTING,
};

} // namespace

const char* FirstMissingExecutorFeature(const plume::RenderDeviceCapabilities& capabilities) noexcept
{
    return plume::RenderFirstMissingFeature(capabilities, kExecutorFeatures.data(), kExecutorFeatures.size());
}

std::string VulkanApiVersionRefusal(std::uint32_t apiVersion)
{
    if (apiVersion >= VK_API_VERSION_1_2)
        return {};
    return "the Vulkan device reports API version " + std::to_string(VK_API_VERSION_MAJOR(apiVersion)) + "." + std::to_string(VK_API_VERSION_MINOR(apiVersion)) +
           ", below the 1.2 the SPIR-V shaders need";
}

HostResult MapWaitResult(const plume::RenderWaitResult& result, const char* operation) noexcept
{
    HostResult mapped;
    mapped.nativeCode = result.nativeCode;
    mapped.operation  = operation;
    switch (result.status)
    {
        case plume::RenderWaitStatus::SIGNALED:
            mapped.status = HostStatus::Ok;
            break;
        case plume::RenderWaitStatus::TIMEOUT:
            mapped.status = HostStatus::Timeout;
            break;
        case plume::RenderWaitStatus::DEVICE_LOST:
            mapped.status = HostStatus::DeviceLost;
            break;
        default:
            mapped.status = HostStatus::Failed;
            break;
    }
    return mapped;
}

HostResult MapSubmitResult(const plume::RenderSubmitResult& result, const char* operation) noexcept
{
    HostResult mapped;
    mapped.nativeCode = result.nativeCode;
    mapped.operation  = operation;
    switch (result.status)
    {
        case plume::RenderSubmitStatus::SUBMITTED:
            mapped.status = HostStatus::Ok;
            break;
        case plume::RenderSubmitStatus::DEVICE_LOST:
            mapped.status = HostStatus::DeviceLost;
            break;
        default:
            mapped.status = HostStatus::Failed;
            break;
    }
    return mapped;
}

HostResult MapPresentResult(const plume::RenderPresentResult& result, const char* operation) noexcept
{
    HostResult mapped;
    mapped.nativeCode = result.nativeCode;
    mapped.operation  = operation;
    switch (result.status)
    {
        case plume::RenderPresentStatus::PRESENTED:
            mapped.status = HostStatus::Ok;
            break;
        case plume::RenderPresentStatus::OCCLUDED:
            mapped.status = HostStatus::Occluded;
            break;
        case plume::RenderPresentStatus::OUT_OF_DATE_OR_SUBOPTIMAL:
            mapped.status = HostStatus::OutOfDate;
            break;
        case plume::RenderPresentStatus::DEVICE_LOST:
            mapped.status = HostStatus::DeviceLost;
            break;
        default:
            mapped.status = HostStatus::Failed;
            break;
    }
    return mapped;
}

struct PlumeHost::Impl
{
    struct Slot
    {
        std::unique_ptr<plume::RenderCommandList>  list;
        std::unique_ptr<plume::RenderCommandFence> fence;
        bool                                       recording = false;
        bool                                       inFlight  = false;
        std::uint64_t                              submitSeq = 0;
    };

    // A Vulkan acquire semaphore may signal again only after the submission that waited on it has completed.
    struct AcquireUse
    {
        enum class State
        {
            Free,
            Acquired,
            Submitted
        };

        State         state = State::Free;
        std::size_t   slot  = 0;
        std::uint64_t seq   = 0;
        std::uint32_t image = 0;
    };

    struct Fault
    {
        bool          armed     = false;
        HostOperation operation = HostOperation::Submit;
        HostStatus    status    = HostStatus::Failed;
        std::uint32_t skip      = 0;
    };

    std::function<void()>                                       beforeResize;
    Config                                                      config;
    std::unique_ptr<plume::RenderInterface>                     renderInterface;
    std::unique_ptr<plume::RenderDevice>                        device;
    std::unique_ptr<plume::RenderCommandQueue>                  queue;
    std::unique_ptr<plume::RenderSwapChain>                     swapChain;
    std::vector<std::unique_ptr<plume::RenderFramebuffer>>      framebuffers;
    std::vector<std::unique_ptr<plume::RenderCommandSemaphore>> acquireSemaphores;
    std::vector<std::unique_ptr<plume::RenderCommandSemaphore>> releaseSemaphores;
    std::vector<Slot>                                           slots;
#if defined(_WIN32)
    plume::D3D12Device* d3dDevice = nullptr;
#endif
    plume::VulkanDevice*    vulkanDevice = nullptr;
    PlumeApi                api          = PlumeApi::D3D12;
    bool                    presentWait  = true;
    std::atomic<HostHealth> health{ HostHealth::Healthy };
    Fault                   fault;
    bool                    presentPending    = false;
    bool                    frameLatencyReady = false;
    plume::RenderWindow     window{};
    std::vector<AcquireUse> acquireUse;
    std::size_t             currentAcquire = 0;
    std::size_t             acquireCursor  = 0;
    std::uint64_t           submitCounter  = 0;
    std::int64_t            heldImage      = -1;
    const char*             terminalCause  = nullptr;
    bool                    resizeNeeded   = false;
    // Whether anything was ever submitted or presented. Until then a failed creation may destroy what exists, since nothing
    // can be using it; afterwards a failure leaks.
    bool everUsed = false;

    bool deviceRemoved() const noexcept
    {
#if defined(_WIN32)
        if (d3dDevice)
        {
            return FAILED(d3dDevice->d3d->GetDeviceRemovedReason());
        }
#endif
        return vulkanDevice && vulkanDevice->getDeviceLostReason() != VK_SUCCESS;
    }

    bool createD3D12Device(std::string& error)
    {
#if !defined(_WIN32)
        error = "no usable D3D12 device: D3D12 exists only on Windows";
        return false;
#else
        renderInterface = plume::CreateD3D12Interface();
        if (!renderInterface)
        {
            error = "no usable D3D12 device: Plume could not create its D3D12 interface";
            return false;
        }
        device = renderInterface->createDevice();
        if (!device)
        {
            error = "no usable D3D12 device: Plume could not create a D3D12 device";
            return false;
        }
        d3dDevice = dynamic_cast<plume::D3D12Device*>(device.get());
        if (!d3dDevice || !d3dDevice->d3d)
        {
            error = "Plume device is not a usable D3D12 device";
            return false;
        }
        queue                = device->createCommandQueue(plume::RenderCommandListType::DIRECT);
        const auto* d3dQueue = dynamic_cast<plume::D3D12CommandQueue*>(queue.get());
        if (!d3dQueue || !d3dQueue->d3d)
        {
            error = "Plume could not create a direct queue";
            return false;
        }
        return true;
#endif
    }

    bool createVulkanDevice(std::string& error)
    {
        std::string refusal;
        renderInterface = createVulkanInterface(window, &refusal);
        if (!renderInterface)
        {
            error = "no usable Vulkan runtime: " + (refusal.empty() ? std::string("Plume could not create its Vulkan interface (no loader, instance or required extension)") : refusal);
            return false;
        }
        device = renderInterface->createDevice();
        if (!device)
        {
            error = "no usable Vulkan device: Plume could not create a Vulkan device";
            return false;
        }
        vulkanDevice = dynamic_cast<plume::VulkanDevice*>(device.get());
        if (!vulkanDevice || vulkanDevice->vk == VK_NULL_HANDLE)
        {
            error = "Plume device is not a usable Vulkan device";
            return false;
        }
        if (const std::string tooOld = VulkanApiVersionRefusal(vulkanDevice->physicalDeviceProperties.apiVersion); !tooOld.empty())
        {
            error = tooOld;
            return false;
        }
        const auto& capabilities = device->getCapabilities();
        if (const char* missing = FirstMissingExecutorFeature(capabilities))
        {
            error = std::string("the Vulkan device lacks a feature the native executor needs: ") + missing;
            return false;
        }
        presentWait             = capabilities.presentWait;
        queue                   = device->createCommandQueue(plume::RenderCommandListType::DIRECT);
        const auto* vulkanQueue = dynamic_cast<plume::VulkanCommandQueue*>(queue.get());
        if (!vulkanQueue || !vulkanQueue->queue)
        {
            error = "Plume could not create a Vulkan direct queue";
            return false;
        }
        seedPipelineCache();
        return true;
    }

    VulkanPipelineCacheIdentity pipelineCacheIdentity() const noexcept
    {
        const auto&                 properties = vulkanDevice->physicalDeviceProperties;
        VulkanPipelineCacheIdentity identity;
        identity.vendorId = properties.vendorID;
        identity.deviceId = properties.deviceID;
        std::copy(std::begin(properties.pipelineCacheUUID), std::end(properties.pipelineCacheUUID), identity.uuid.begin());
        return identity;
    }

    // Runs before the producer exists, so no other thread creates pipelines during the merge.
    void seedPipelineCache()
    {
        if (config.pipelineCacheFile.empty())
            return;
        const auto loaded = LoadVulkanPipelineCacheFile(config.pipelineCacheFile, pipelineCacheIdentity());
        switch (loaded.status)
        {
            case VulkanPipelineCacheLoad::Loaded:
                if (device->seedPipelineCache(loaded.data.data(), loaded.data.size()))
                    REXLOG_INFO("Vulkan pipeline cache: seeded {} bytes", loaded.data.size());
                else
                    REXLOG_WARN("Vulkan pipeline cache: the device did not accept the saved cache; pipelines compile from scratch");
                break;
            case VulkanPipelineCacheLoad::Missing:
                REXLOG_INFO("Vulkan pipeline cache: no saved cache; pipelines compile from scratch");
                break;
            case VulkanPipelineCacheLoad::Dropped:
                REXLOG_WARN("Vulkan pipeline cache: dropped the saved cache ({})", loaded.detail);
                break;
            case VulkanPipelineCacheLoad::Unreadable:
                REXLOG_WARN("Vulkan pipeline cache: could not use the saved cache ({})", loaded.detail);
                break;
        }
    }

    // Only after a proven teardown: a stopped or lost device is never asked for its cache.
    void savePipelineCache()
    {
        if (config.pipelineCacheFile.empty() || deviceRemoved())
            return;
        std::vector<std::uint8_t> data;
        if (!device->getPipelineCacheData(data))
        {
            REXLOG_WARN("Vulkan pipeline cache: the device returned no cache to save");
            return;
        }
        std::string error;
        if (SaveVulkanPipelineCacheFile(config.pipelineCacheFile, data, pipelineCacheIdentity(), error))
            REXLOG_INFO("Vulkan pipeline cache: saved {} bytes", data.size());
        else
            REXLOG_WARN("Vulkan pipeline cache: not saved ({})", error);
    }

    // Plume hands back list and fence objects even when the native creation
    // failed, so only the native handle proves them.
    bool slotValid(const Slot& slot) const
    {
        if (api == PlumeApi::Vulkan)
        {
            const auto* vulkanList  = dynamic_cast<plume::VulkanCommandList*>(slot.list.get());
            const auto* vulkanFence = dynamic_cast<plume::VulkanCommandFence*>(slot.fence.get());
            return vulkanList && vulkanList->vk != VK_NULL_HANDLE && vulkanFence && vulkanFence->vk != VK_NULL_HANDLE;
        }
#if defined(_WIN32)
        const auto* d3dList  = dynamic_cast<plume::D3D12CommandList*>(slot.list.get());
        const auto* d3dFence = dynamic_cast<plume::D3D12CommandFence*>(slot.fence.get());
        return d3dList && d3dList->d3d && d3dFence && d3dFence->d3d;
#else
        return false;
#endif
    }

    plume::RenderResizeResult resizeChecked()
    {
        if (api == PlumeApi::Vulkan)
        {
            return static_cast<plume::VulkanSwapChain&>(*swapChain).resizeChecked();
        }
#if defined(_WIN32)
        return static_cast<plume::D3D12SwapChain&>(*swapChain).resizeChecked();
#else
        return {};
#endif
    }

    plume::VulkanSwapChain& vulkanChain() noexcept
    {
        return static_cast<plume::VulkanSwapChain&>(*swapChain);
    }

    // The Vulkan path is fail-stop apart from cache seeding. After the first failed or unknown-outcome call
    // later calls return the failure, nothing is reused or destroyed, and the destructor leaves the
    // Vulkan stack alone. D3D12 only raises.
    void failStop(const char* cause) noexcept
    {
        if (api != PlumeApi::Vulkan)
        {
            raise(HostHealth::Failed);
            return;
        }
        if (!terminalCause)
        {
            terminalCause = cause;
        }
        auto current = health.load();
        while (current != HostHealth::DeviceLost && current != HostHealth::Failed && !health.compare_exchange_weak(current, HostHealth::Failed))
        {
        }
    }

    bool stopped() const noexcept
    {
        return terminalCause != nullptr;
    }

    // Ok, occluded and out of date are normal; a timeout against the caller's deadline is normal only
    // where the caller says so and never changes health. Anything else stops the host before another call.
    HostResult checked(HostResult result, const char* cause, bool timeoutOk = false) noexcept
    {
        switch (result.status)
        {
            case HostStatus::Ok:
            case HostStatus::Occluded:
            case HostStatus::OutOfDate:
                return result;
            case HostStatus::Timeout:
                if (timeoutOk)
                {
                    return result;
                }
                break;
            default:
                break;
        }
        failStop(cause);
        if (result.status == HostStatus::DeviceLost)
        {
            raise(HostHealth::DeviceLost);
        }
        return result;
    }

    bool listRecording(plume::RenderCommandList& list) const noexcept
    {
        const auto* vulkanList = dynamic_cast<const plume::VulkanCommandList*>(&list);
        return vulkanList && vulkanList->recordingResult == VK_SUCCESS;
    }

    HostResult failedResult(const char* cause) noexcept
    {
        failStop(cause);
        HostResult result;
        result.status    = HostStatus::Failed;
        result.operation = cause;
        return result;
    }

    bool syncReleaseSemaphores()
    {
        while (releaseSemaphores.size() < swapChain->getTextureCount())
        {
            releaseSemaphores.push_back(device->createCommandSemaphore());
            if (!releaseSemaphores.back() || !releaseSemaphores.back()->isValid())
            {
                return false;
            }
        }
        return true;
    }

    bool addAcquireSemaphore()
    {
        acquireSemaphores.push_back(device->createCommandSemaphore());
        acquireUse.emplace_back();
        return acquireSemaphores.back() && acquireSemaphores.back()->isValid();
    }

    void reapSettled()
    {
        for (auto& use : acquireUse)
        {
            if (use.state == AcquireUse::State::Submitted && !(slots[use.slot].inFlight && slots[use.slot].submitSeq == use.seq))
            {
                use = {};
            }
        }
    }

    bool slotRecording() const noexcept
    {
        return std::any_of(slots.begin(), slots.end(), [](const Slot& slot)
                           {
                               return slot.recording;
                           });
    }

    // One empty batch waits on every acquire no submission consumed, the only way to consume an
    // acquire semaphore. Not completing in its wait is terminal.
    HostResult consumeAcquired(OperationDeadline& deadline, bool releaseImages)
    {
        HostResult result;
        result.status    = HostStatus::Ok;
        result.operation = "consume acquired images";
        std::array<plume::RenderCommandSemaphore*, 16> waits{};
        std::array<std::uint32_t, 16>                  images{};
        std::array<std::size_t, 16>                    entries{};
        std::uint32_t                                  count = 0;
        for (std::size_t index = 0; index < acquireUse.size() && count < waits.size(); ++index)
        {
            if (acquireUse[index].state == AcquireUse::State::Acquired)
            {
                waits[count]   = acquireSemaphores[index].get();
                images[count]  = acquireUse[index].image;
                entries[count] = index;
                ++count;
            }
        }
        if (count == 0 || deviceRemoved())
        {
            return result;
        }
        const std::size_t index  = slots.size() - 1;
        auto&             marker = slots[index];
        if (auto started = waitSlot(index, deadline, DeadlinePhase::Host); !started.Ok())
        {
            return started;
        }
        marker.list->begin();
        if (!listRecording(*marker.list))
        {
            return failedResult("the consume batch could not be recorded");
        }
        marker.list->end();
        if (!listRecording(*marker.list))
        {
            return failedResult("the consume batch could not end recording");
        }
        marker.submitSeq                          = ++submitCounter;
        const plume::RenderCommandList* lists[]   = { marker.list.get() };
        const auto                      submitted = queue->executeCommandListsChecked(lists, 1, waits.data(), count, nullptr, 0, marker.fence.get());
        marker.inFlight                           = true;
        everUsed                                  = true;
        if (submitted.status != plume::RenderSubmitStatus::SUBMITTED)
        {
            return checked(MapSubmitResult(submitted, "consume acquired images"), "the consume batch was not submitted");
        }
        if (auto done = waitSlot(index, deadline, DeadlinePhase::Host); !done.Ok())
        {
            return done.status == HostStatus::Timeout ? failedResult("the consume batch did not complete in its wait") : done;
        }
        for (std::uint32_t k = 0; k < count; ++k)
        {
            acquireUse[entries[k]] = {};
        }
        heldImage = -1;
        if (releaseImages && !vulkanChain().releaseImages(images.data(), count))
        {
            return failedResult("releasing the acquired images failed");
        }
        return result;
    }

    bool abandonedAfterWork() const noexcept
    {
        return api == PlumeApi::Vulkan && heldImage >= 0 && (acquireUse[currentAcquire].state != AcquireUse::State::Acquired || slotRecording());
    }

    // A frame that acquired an image but recorded or submitted nothing is undone with the maintenance
    // extension (acquire consumed, image released). Any other abandoned frame is terminal.
    HostResult undoAbandonedFrame(OperationDeadline& deadline)
    {
        HostResult result;
        result.status    = HostStatus::Ok;
        result.operation = "undo abandoned frame";
        if (api != PlumeApi::Vulkan || heldImage < 0)
        {
            return result;
        }
        if (abandonedAfterWork())
        {
            return failedResult("a frame was abandoned after it was recorded or submitted");
        }
        if (!device->getCapabilities().swapChainMaintenance)
        {
            return failedResult("a frame was abandoned after its acquire, which needs VK_EXT_swapchain_maintenance1 to undo");
        }
        if (deadline.Expired())
        {
            result.status    = HostStatus::Timeout;
            result.operation = "undo of an abandoned frame deferred: the deadline expired";
            return result;
        }
        return consumeAcquired(deadline, true);
    }

    HostResult pickAcquireSemaphore(OperationDeadline& deadline, std::size_t& index)
    {
        HostResult result;
        result.operation    = "pick acquire semaphore";
        const auto takeFree = [&]()
        {
            const std::size_t count = acquireSemaphores.size();
            for (std::size_t step = 0; step < count; ++step)
            {
                const std::size_t candidate = (acquireCursor + step) % count;
                if (acquireUse[candidate].state == AcquireUse::State::Free)
                {
                    index         = candidate;
                    acquireCursor = (candidate + 1) % count;
                    result.status = HostStatus::Ok;
                    return true;
                }
            }
            return false;
        };
        reapSettled();
        if (takeFree())
        {
            return result;
        }
        for (std::size_t candidate = 0; candidate < acquireUse.size(); ++candidate)
        {
            if (acquireUse[candidate].state != AcquireUse::State::Submitted)
            {
                continue;
            }
            if (auto waited = waitSlot(acquireUse[candidate].slot, deadline, DeadlinePhase::Host); !waited.Ok())
            {
                return waited;
            }
            reapSettled();
            if (takeFree())
            {
                return result;
            }
        }
        return failedResult("no acquire semaphore is free");
    }

    void markAcquireSubmitted(const plume::RenderCommandSemaphore* wait, std::size_t slotIndex, std::uint64_t seq) noexcept
    {
        if (!wait)
        {
            return;
        }
        for (std::size_t index = 0; index < acquireSemaphores.size(); ++index)
        {
            if (acquireSemaphores[index].get() == wait && acquireUse[index].state == AcquireUse::State::Acquired)
            {
                acquireUse[index].state = AcquireUse::State::Submitted;
                acquireUse[index].slot  = slotIndex;
                acquireUse[index].seq   = seq;
            }
        }
    }

    HostResult acquireVulkan(std::uint32_t& textureIndex, OperationDeadline& deadline)
    {
        std::size_t index = 0;
        if (auto picked = pickAcquireSemaphore(deadline, index); !picked.Ok())
        {
            return picked;
        }
        const auto allotted = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.Allot(config.waitCap));
        const auto start    = OperationDeadline::Clock::now();
        const auto acquired = swapChain->acquireTextureChecked(acquireSemaphores[index].get(), &textureIndex, static_cast<std::uint64_t>(allotted.count()));
        deadline.Charge(DeadlinePhase::Host, OperationDeadline::Clock::now() - start);
        HostResult result;
        result.nativeCode = acquired.nativeCode;
        result.operation  = "acquire backbuffer";
        switch (acquired.status)
        {
            case plume::RenderAcquireStatus::ACQUIRED:
            case plume::RenderAcquireStatus::SUBOPTIMAL:
                acquireUse[index] = { AcquireUse::State::Acquired, 0, 0, textureIndex };
                heldImage         = textureIndex;
                if (acquired.status == plume::RenderAcquireStatus::SUBOPTIMAL)
                {
                    resizeNeeded = true;
                }
                if (textureIndex >= framebuffers.size())
                {
                    return failedResult("the acquire returned an unknown image");
                }
                currentAcquire = index;
                result.status  = HostStatus::Ok;
                break;
            case plume::RenderAcquireStatus::OUT_OF_DATE:
                resizeNeeded  = true;
                result.status = HostStatus::OutOfDate;
                break;
            case plume::RenderAcquireStatus::TIMEOUT:
                result.status = HostStatus::Timeout;
                break;
            case plume::RenderAcquireStatus::DEVICE_LOST:
                result.status = HostStatus::DeviceLost;
                return checked(result, "the acquire reported device loss");
            default:
                return failedResult("the acquire failed");
        }
        return result;
    }

    // Consume outstanding acquires, finish every submission and prove every present before the swap
    // chain and semaphores are destroyed. False when not provable within the deadline. Without present
    // fences vkQueueWaitIdle has no timeout and can outlast it.
    bool quiesceForTeardown(OperationDeadline& deadline)
    {
        if (!consumeAcquired(deadline, false).Ok())
        {
            return false;
        }
        for (std::size_t index = 0; index < slots.size(); ++index)
        {
            if (slots[index].inFlight && !waitSlot(index, deadline, DeadlinePhase::Host).Ok())
            {
                return false;
            }
        }
        reapSettled();
        auto& chain = vulkanChain();
        if (chain.hasUnprovenPresents())
        {
            return false;
        }
        if (chain.presentFencesEnabled())
        {
            const auto allotted = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.Allot(config.waitCap));
            return chain.waitPresentsComplete(static_cast<std::uint64_t>(allotted.count())).status == plume::RenderWaitStatus::SIGNALED && !chain.hasUnprovenPresents();
        }
        return chain.waitPresentIdle().status == plume::RenderWaitStatus::SIGNALED;
    }

    HostResult quiesceForResize(OperationDeadline& deadline)
    {
        HostResult refused;
        refused.status = HostStatus::Timeout;
        if (slotRecording())
        {
            refused.operation = "resize refused: a slot is recording";
            return refused;
        }
        if (auto undone = undoAbandonedFrame(deadline); !undone.Ok())
        {
            return undone;
        }
        for (std::size_t index = 0; index < slots.size(); ++index)
        {
            if (!slots[index].inFlight)
            {
                continue;
            }
            if (auto waited = waitSlot(index, deadline, DeadlinePhase::Host); !waited.Ok())
            {
                if (waited.status == HostStatus::Timeout)
                {
                    refused.operation = "resize refused: submitted work is not yet complete";
                    return refused;
                }
                return waited;
            }
        }
        reapSettled();
        auto& chain = vulkanChain();
        if (chain.hasUnprovenPresents())
        {
            return failedResult("a present could not be proven complete");
        }
        if (chain.presentFencesEnabled())
        {
            const auto allotted = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.Allot(config.waitCap));
            const auto start    = OperationDeadline::Clock::now();
            const auto waited   = chain.waitPresentsComplete(static_cast<std::uint64_t>(allotted.count()));
            deadline.Charge(DeadlinePhase::Host, OperationDeadline::Clock::now() - start);
            if (waited.status == plume::RenderWaitStatus::TIMEOUT)
            {
                refused.operation = "resize refused: presents are not yet complete";
                return refused;
            }
            if (waited.status != plume::RenderWaitStatus::SIGNALED || chain.hasUnprovenPresents())
            {
                return failedResult("the present fences could not be waited on");
            }
        }
        else if (chain.waitPresentIdle().status != plume::RenderWaitStatus::SIGNALED)
        {
            return failedResult("waiting for the queue to idle failed");
        }
        presentPending = false;
        refused.status = HostStatus::Ok;
        return refused;
    }

    void leakVulkan()
    {
        for (auto& framebuffer : framebuffers)
        {
            (void)framebuffer.release();
        }
        for (auto& semaphore : releaseSemaphores)
        {
            (void)semaphore.release();
        }
        for (auto& semaphore : acquireSemaphores)
        {
            (void)semaphore.release();
        }
        for (auto& slot : slots)
        {
            (void)slot.list.release();
            (void)slot.fence.release();
        }
        (void)swapChain.release();
        (void)queue.release();
        (void)device.release();
        (void)renderInterface.release();
    }

    void raise(HostHealth next) noexcept
    {
        auto current = health.load();
        while (healthRank(next) > healthRank(current) && !health.compare_exchange_weak(current, next))
        {
        }
    }

    // A failed submit or wait leaves GPU work unaccounted for; any other failure is terminal without outstanding work.
    void observe(HostOperation operation, const HostResult& result) noexcept
    {
        switch (result.status)
        {
            case HostStatus::DeviceLost:
                raise(HostHealth::DeviceLost);
                break;
            case HostStatus::Timeout:
                raise(HostHealth::Unproved);
                break;
            case HostStatus::Failed:
                raise(operation == HostOperation::Present ? HostHealth::Failed : HostHealth::Unproved);
                break;
            default:
                break;
        }
    }

    HostResult terminal(const char* operation) const noexcept
    {
        HostResult result;
        result.status    = health == HostHealth::DeviceLost ? HostStatus::DeviceLost : HostStatus::Failed;
        result.operation = terminalCause ? terminalCause : operation;
        return result;
    }

    bool takeFault(HostOperation operation, HostStatus& status) noexcept
    {
        if (!fault.armed || fault.operation != operation)
        {
            return false;
        }
        if (fault.skip != 0)
        {
            --fault.skip;
            return false;
        }
        fault.armed = false;
        status      = fault.status;
        return true;
    }

    bool createFramebuffers()
    {
        std::vector<std::unique_ptr<plume::RenderFramebuffer>> built;
        for (std::uint32_t index = 0; index < swapChain->getTextureCount(); ++index)
        {
            const plume::RenderTexture*  color = swapChain->getTexture(index);
            plume::RenderFramebufferDesc desc;
            desc.colorAttachments      = &color;
            desc.colorAttachmentsCount = 1;
            auto framebuffer           = device->createFramebuffer(desc);
            if (!framebuffer || !framebuffer->isValid())
            {
                if (api == PlumeApi::Vulkan && everUsed)
                {
                    for (auto& done : built)
                    {
                        (void)done.release();
                    }
                    (void)framebuffer.release();
                }
                return false;
            }
            built.push_back(std::move(framebuffer));
        }
        framebuffers = std::move(built);
        return true;
    }

    // A present is queued after the fence of the work that drew it, so slot fences do not prove the
    // backbuffer idle; an empty marker submitted afterwards completes only once the present work is done.
    HostResult retirePresentWork(OperationDeadline& deadline)
    {
        HostResult done;
        done.status    = HostStatus::Ok;
        done.operation = "retire present work";
        if (!presentPending || deviceRemoved())
        {
            return done;
        }
        if (api == PlumeApi::Vulkan)
        {
            auto& chain = vulkanChain();
            if (chain.hasUnprovenPresents())
            {
                return failedResult("a present could not be proven complete");
            }
            if (!chain.presentFencesEnabled())
            {
                if (std::any_of(slots.begin(), slots.end(), [](const Slot& slot)
                                {
                                    return slot.inFlight;
                                }))
                {
                    done.status    = HostStatus::Timeout;
                    done.operation = "present work waits for submitted work";
                    return done;
                }
                auto idle = checked(MapWaitResult(chain.waitPresentIdle(), "wait for queue idle"), "waiting for the queue to idle failed");
                if (idle.Ok())
                {
                    presentPending = false;
                }
                return idle;
            }
            const auto allotted = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.Allot(config.waitCap));
            const auto start    = OperationDeadline::Clock::now();
            const auto waited   = chain.waitPresentsComplete(static_cast<std::uint64_t>(allotted.count()));
            deadline.Charge(DeadlinePhase::Host, OperationDeadline::Clock::now() - start);
            auto result = checked(MapWaitResult(waited, "wait for present fences"), "the present fences could not be waited on", true);
            if (result.Ok() && chain.hasUnprovenPresents())
            {
                return failedResult("a present could not be proven complete");
            }
            if (result.Ok())
            {
                presentPending = false;
            }
            return result;
        }
        const std::size_t index  = slots.size() - 1;
        auto&             marker = slots[index];
        if (auto waited = waitSlot(index, deadline, DeadlinePhase::Host); !waited.Ok())
        {
            return waited;
        }
        marker.list->begin();
        marker.list->end();
        const plume::RenderCommandList* lists[]   = { marker.list.get() };
        const auto                      submitted = queue->executeCommandListsChecked(lists, 1, nullptr, 0, nullptr, 0, marker.fence.get());
        marker.inFlight                           = true;
        auto result                               = MapSubmitResult(submitted, "retire present work");
        observe(HostOperation::Submit, result);
        if (!result.Ok())
        {
            return result;
        }
        result = waitSlot(index, deadline, DeadlinePhase::Host);
        if (result.Ok())
        {
            presentPending = false;
        }
        return result;
    }

    HostResult waitSlot(std::size_t slotIndex, OperationDeadline& deadline, DeadlinePhase phase)
    {
        if (stopped())
        {
            return terminal("wait for slot fence");
        }
        auto& slot = slots[slotIndex];
        if (!slot.inFlight)
        {
            HostResult done;
            done.status    = HostStatus::Ok;
            done.operation = "wait for slot fence";
            return done;
        }
        HostStatus injected = HostStatus::Ok;
        if (takeFault(HostOperation::Wait, injected))
        {
            HostResult result;
            result.status    = injected;
            result.operation = "wait for slot fence (injected)";
            if (api == PlumeApi::Vulkan)
            {
                return checked(result, "a slot fence could not be waited on", true);
            }
            observe(HostOperation::Wait, result);
            return result;
        }
        const auto allotted = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.Allot(config.waitCap));
        const auto start    = OperationDeadline::Clock::now();
        const auto waited   = queue->waitForCommandFence(slot.fence.get(), static_cast<std::uint64_t>(allotted.count()));
        deadline.Charge(phase, OperationDeadline::Clock::now() - start);
        auto result = MapWaitResult(waited, "wait for slot fence");
        if (result.Ok())
        {
            slot.inFlight = false;
        }
        if (api == PlumeApi::Vulkan)
        {
            return checked(result, "a slot fence could not be waited on", true);
        }
        observe(HostOperation::Wait, result);
        return result;
    }
};

PlumeHost::PlumeHost()
: impl_(std::make_unique<Impl>())
{
}

PlumeHost::~PlumeHost()
{
    if (impl_ && impl_->api == PlumeApi::Vulkan && impl_->swapChain)
    {
        auto& impl     = *impl_;
        auto  deadline = OperationDeadline::After(impl.config.waitCap);
        // Leak or destroy is decided from state first: a stopped host, or a frame abandoned after work was
        // recorded or submitted, leaves everything alone and submits nothing.
        if (impl.abandonedAfterWork())
        {
            impl.failStop("a frame was abandoned after it was recorded or submitted");
        }
        else if (impl.heldImage >= 0 && !impl.device->getCapabilities().swapChainMaintenance)
        {
            impl.failStop("a frame was abandoned after its acquire, which needs VK_EXT_swapchain_maintenance1 to undo");
        }
        bool leak = impl.stopped();
        if (!leak && !impl.deviceRemoved())
        {
            leak = !impl.quiesceForTeardown(deadline);
        }
        if (!leak)
        {
            impl.framebuffers.clear();
            impl.swapChain.reset();
            leak = impl.vulkanDevice && impl.vulkanDevice->hasLeakedObjects();
        }
        if (leak)
        {
            std::fprintf(stderr, "PlumeHost: the Vulkan host is left undestroyed (%s).\n", impl.terminalCause ? impl.terminalCause : "its work could not be proven finished");
            impl.leakVulkan();
            return;
        }
        impl.releaseSemaphores.clear();
        impl.acquireSemaphores.clear();
        impl.slots.clear();
        impl.savePipelineCache();
    }
}

std::unique_ptr<PlumeHost> PlumeHost::Create(const Config& config, std::string& error, PlumeApi api)
{
    error.clear();
    plume::RenderWindow window{};
#if defined(_WIN32)
    window = reinterpret_cast<plume::RenderWindow>(config.nativeWindow);
#endif
    if (!windowSet(window) || config.bufferCount < 2 || config.workSlots == 0 || config.workSlots > 8)
    {
        error = "presentation host requires a window, at least two buffers and one to eight work slots";
        return nullptr;
    }
    std::unique_ptr<PlumeHost> host(new PlumeHost);
    auto&                      impl = *host->impl_;
    impl.config                     = config;
    impl.api                        = api;
    impl.window                     = window;
    if (!(api == PlumeApi::Vulkan ? impl.createVulkanDevice(error) : impl.createD3D12Device(error)))
    {
        return nullptr;
    }
    const auto& adapter = impl.device->getDescription();
    REXLOG_INFO("Native graphics: api={} adapter={} driver_version={} dedicated_video_bytes={}",
                api == PlumeApi::Vulkan ? "vulkan" : "d3d12",
                adapter.name,
                adapter.driverVersion,
                adapter.dedicatedVideoMemory);
    if (!windowValid(window))
    {
#if defined(_WIN32)
        error = "no usable window: the presentation HWND is invalid";
#else
        error = "no usable window: the presentation window handle is invalid";
#endif
        return nullptr;
    }
    // Vulkan frame latency counts Plume's present ids; zero would wait for a frame never presented.
    const std::uint32_t        maxFrameLatency = api == PlumeApi::Vulkan ? std::max(config.maxFrameLatency, 1U) : config.maxFrameLatency;
    plume::RenderSwapChainDesc swapChainDesc(window, plume::RenderFormat::R8G8B8A8_UNORM, config.bufferCount, impl.presentWait, maxFrameLatency);
    if (api == PlumeApi::Vulkan)
    {
        swapChainDesc.enablePresentFences    = impl.device->getCapabilities().swapChainMaintenance;
        swapChainDesc.deferRetiredSwapChains = true;
        swapChainDesc.transferSource         = config.transferSource;
    }
    impl.swapChain = impl.queue->createSwapChain(swapChainDesc);
    if (api == PlumeApi::Vulkan && impl.swapChain)
    {
        impl.swapChain->setVsyncEnabled(config.vsync);
        const auto sized = impl.resizeChecked();
        if (sized.status != plume::RenderResizeStatus::RESIZED)
        {
            error = "Plume could not create a Vulkan swap chain for the window (status " + std::to_string(static_cast<int>(sized.status)) + ", VkResult " + std::to_string(sized.nativeCode) + "); the surface may not offer R8G8B8A8_UNORM";
            return nullptr;
        }
        if ((impl.vulkanChain().imageUsageGranted & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0)
        {
            error = "the surface does not offer color attachment usage for swap chain images, which the presentation host renders with";
            return nullptr;
        }
    }
    if (!impl.swapChain || impl.swapChain->isEmpty())
    {
        // A D3D12 swap chain whose construction failed has no texture entries and its destructor indexes
        // them, so it is intentionally never destroyed.
        if (api == PlumeApi::D3D12)
        {
            (void)impl.swapChain.release();
        }
        error = "Plume could not create a swap chain for the window";
        return nullptr;
    }
    if (api == PlumeApi::D3D12)
    {
        impl.swapChain->setVsyncEnabled(config.vsync);
    }
    const std::size_t acquireCount = api == PlumeApi::Vulkan ? std::max<std::size_t>(config.workSlots, 2) : 1;
    for (std::size_t index = 0; index < acquireCount; ++index)
    {
        if (!impl.addAcquireSemaphore())
        {
            error = "Plume could not create an acquire semaphore";
            return nullptr;
        }
    }
    if (!impl.syncReleaseSemaphores())
    {
        error = "Plume could not create presentation semaphores";
        return nullptr;
    }
    for (std::uint32_t index = 0; index <= config.workSlots; ++index)
    {
        Impl::Slot slot;
        slot.list = impl.queue->createCommandList();
        if (!slot.list || !slot.list->isValid())
        {
            error = "Plume could not create a command list";
            return nullptr;
        }
        slot.fence = impl.device->createCommandFence();
        if (!impl.slotValid(slot))
        {
            error = "Plume could not create a command list or fence";
            return nullptr;
        }
        impl.slots.push_back(std::move(slot));
    }
    if (!impl.createFramebuffers())
    {
        error = "Plume could not create presentation framebuffers (a render pass or framebuffer failed)";
        return nullptr;
    }
    return host;
}

plume::RenderDevice& PlumeHost::Device() noexcept
{
    return *impl_->device;
}

plume::RenderCommandQueue& PlumeHost::Queue() noexcept
{
    return *impl_->queue;
}

plume::RenderSwapChain& PlumeHost::SwapChain() noexcept
{
    return *impl_->swapChain;
}

bool PlumeHost::TransferSourceGranted() const noexcept
{
    return impl_->api == PlumeApi::Vulkan && impl_->swapChain && static_cast<const plume::VulkanSwapChain&>(*impl_->swapChain).transferSourceGranted;
}

ID3D12Device* PlumeHost::NativeDevice() const noexcept
{
#if defined(_WIN32)
    return impl_->d3dDevice ? impl_->d3dDevice->d3d : nullptr;
#else
    return nullptr;
#endif
}

NativeGraphicsBackend PlumeHost::Backend() const noexcept
{
    return impl_->api == PlumeApi::Vulkan ? NativeGraphicsBackend::Vulkan : NativeGraphicsBackend::D3D12;
}

NativeGraphicsDevice PlumeHost::GraphicsDevice() const noexcept
{
    if (impl_->api == PlumeApi::Vulkan)
    {
        return { Backend(), nullptr, nullptr, impl_->device.get(), impl_->queue.get() };
    }
#if defined(_WIN32)
    const auto* queue = static_cast<const plume::D3D12CommandQueue*>(impl_->queue.get());
    return { Backend(), impl_->d3dDevice->d3d, queue->d3d, impl_->device.get() };
#else
    return { Backend(), nullptr, nullptr, impl_->device.get() };
#endif
}

plume::RenderFramebuffer* PlumeHost::Framebuffer(std::uint32_t textureIndex) noexcept
{
    return textureIndex < impl_->framebuffers.size() ? impl_->framebuffers[textureIndex].get() : nullptr;
}

plume::RenderCommandSemaphore* PlumeHost::AcquireSemaphore() noexcept
{
    return impl_->acquireSemaphores[impl_->currentAcquire].get();
}

plume::RenderCommandSemaphore* PlumeHost::ReleaseSemaphore(std::uint32_t textureIndex) noexcept
{
    return textureIndex < impl_->releaseSemaphores.size() ? impl_->releaseSemaphores[textureIndex].get() : nullptr;
}

HostResult PlumeHost::BeginSlot(std::size_t slot, OperationDeadline& deadline)
{
    auto& impl = *impl_;
    if (impl.stopped())
    {
        return impl.terminal("begin slot");
    }
    if (slot >= impl.config.workSlots || impl.slots[slot].recording)
    {
        HostResult result;
        result.operation = "begin slot";
        return result;
    }
    if (impl.health != HostHealth::Healthy)
    {
        return impl.terminal("begin slot");
    }
    if (auto result = impl.waitSlot(slot, deadline, DeadlinePhase::Host); !result.Ok())
    {
        return result;
    }
    impl.slots[slot].list->begin();
    if (impl.api == PlumeApi::Vulkan && !impl.listRecording(*impl.slots[slot].list))
    {
        return impl.failedResult("a command list could not begin recording");
    }
    impl.slots[slot].recording = true;
    HostResult result;
    result.status    = HostStatus::Ok;
    result.operation = "begin slot";
    return result;
}

plume::RenderCommandList& PlumeHost::SlotList(std::size_t slot) noexcept
{
    return *impl_->slots[slot].list;
}

HostResult PlumeHost::SubmitSlot(std::size_t slotIndex, plume::RenderCommandSemaphore* wait, plume::RenderCommandSemaphore* signal)
{
    auto& impl = *impl_;
    if (impl.stopped())
    {
        return impl.terminal("submit slot");
    }
    if (slotIndex >= impl.config.workSlots || !impl.slots[slotIndex].recording)
    {
        HostResult result;
        result.operation = "submit slot";
        return result;
    }
    auto& slot = impl.slots[slotIndex];
    slot.list->end();
    slot.recording = false;
    if (impl.api == PlumeApi::Vulkan && !impl.listRecording(*slot.list))
    {
        return impl.failedResult("a command list could not end recording");
    }
    if (impl.health != HostHealth::Healthy)
    {
        return impl.terminal("submit slot");
    }
    HostStatus injected = HostStatus::Ok;
    if (impl.takeFault(HostOperation::Submit, injected))
    {
        HostResult result;
        result.status    = injected;
        result.operation = "submit slot (injected)";
        if (impl.api == PlumeApi::Vulkan)
        {
            return impl.checked(result, "a submit failed");
        }
        impl.observe(HostOperation::Submit, result);
        return result;
    }
    slot.submitSeq                            = ++impl.submitCounter;
    const plume::RenderCommandList* lists[]   = { slot.list.get() };
    plume::RenderCommandSemaphore*  waits[]   = { wait };
    plume::RenderCommandSemaphore*  signals[] = { signal };
    const auto                      submitted = impl.queue->executeCommandListsChecked(lists, 1, wait ? waits : nullptr, wait ? 1U : 0U, signal ? signals : nullptr, signal ? 1U : 0U, slot.fence.get());
    // Even a failed submit may have issued earlier steps; the fence keeps the failure for the next wait.
    slot.inFlight = true;
    impl.everUsed = true;
    auto result   = MapSubmitResult(submitted, "ExecuteCommandLists");
    if (impl.api == PlumeApi::Vulkan)
    {
        if (result.Ok())
        {
            impl.markAcquireSubmitted(wait, slotIndex, slot.submitSeq);
        }
        return impl.checked(result, "a submit failed");
    }
    impl.observe(HostOperation::Submit, result);
    return result;
}

HostResult PlumeHost::WaitSlot(std::size_t slot, OperationDeadline& deadline, DeadlinePhase phase)
{
    if (impl_->stopped())
    {
        return impl_->terminal("wait slot");
    }
    if (slot >= impl_->config.workSlots)
    {
        HostResult result;
        result.operation = "wait slot";
        return result;
    }
    return impl_->waitSlot(slot, deadline, phase);
}

bool PlumeHost::SlotInFlight(std::size_t slot) const noexcept
{
    return slot < impl_->config.workSlots && impl_->slots[slot].inFlight;
}

HostResult PlumeHost::Drain(OperationDeadline& deadline)
{
    auto& impl = *impl_;
    if (impl.stopped())
    {
        return impl.terminal("drain");
    }
    if (impl.abandonedAfterWork())
    {
        return impl.failedResult("a frame was abandoned after it was recorded or submitted");
    }
    HostResult worst;
    worst.status    = HostStatus::Ok;
    worst.operation = "drain";
    const auto rank = [](HostStatus status)
    {
        switch (status)
        {
            case HostStatus::Ok:
                return 0;
            case HostStatus::Failed:
                return 1;
            case HostStatus::Timeout:
                return 2;
            default:
                return 3;
        }
    };
    for (std::size_t slot = 0; slot < impl.config.workSlots; ++slot)
    {
        if (!impl.slots[slot].inFlight)
        {
            continue;
        }
        auto result = impl.waitSlot(slot, deadline, DeadlinePhase::Host);
        if (impl.stopped())
        {
            return result;
        }
        if (rank(result.status) > rank(worst.status))
        {
            worst = result;
        }
    }
    // A spent deadline is not extended: a Vulkan wait after a failed or timed out one would block on unaccounted work.
    if (impl.api != PlumeApi::Vulkan || worst.Ok())
    {
        if (auto retired = impl.retirePresentWork(deadline); rank(retired.status) > rank(worst.status))
        {
            worst = retired;
        }
    }
    impl.reapSettled();
    return worst;
}

HostResult PlumeHost::AcquireBackbuffer(std::uint32_t& textureIndex, OperationDeadline& deadline)
{
    auto& impl = *impl_;
    if (impl.health != HostHealth::Healthy)
    {
        return impl.terminal("acquire backbuffer");
    }
    if (auto undone = impl.undoAbandonedFrame(deadline); !undone.Ok())
    {
        return undone;
    }
    if (!impl.presentWait)
    {
        impl.frameLatencyReady = true;
    }
    if (!impl.frameLatencyReady)
    {
        const auto start    = OperationDeadline::Clock::now();
        const auto allotted = deadline.Allot(impl.config.waitCap);
        const auto paced    = MapWaitResult(impl.swapChain->wait(static_cast<std::uint64_t>(allotted.count())), "frame latency wait");
        deadline.Charge(DeadlinePhase::Host, OperationDeadline::Clock::now() - start);
        if (!paced.Ok())
        {
            if (impl.api == PlumeApi::Vulkan && paced.status == HostStatus::Failed && (paced.nativeCode == static_cast<std::int32_t>(VK_ERROR_OUT_OF_DATE_KHR) || paced.nativeCode == static_cast<std::int32_t>(VK_SUBOPTIMAL_KHR)))
            {
                HostResult resize = paced;
                resize.status     = HostStatus::OutOfDate;
                impl.resizeNeeded = true;
                return resize;
            }
            if (impl.api == PlumeApi::Vulkan)
            {
                return impl.checked(paced, "the frame latency wait failed", true);
            }
            impl.observe(HostOperation::Wait, paced);
            return paced;
        }
        impl.frameLatencyReady = true;
    }
    if (impl.api == PlumeApi::Vulkan)
    {
        return impl.acquireVulkan(textureIndex, deadline);
    }
    HostResult result;
    result.operation = "acquire backbuffer";
    if (impl.swapChain->acquireTexture(impl.acquireSemaphores[0].get(), &textureIndex) && textureIndex < impl.framebuffers.size())
    {
        result.status = HostStatus::Ok;
    }
    impl.observe(HostOperation::Present, result);
    return result;
}

HostResult PlumeHost::Present(std::uint32_t textureIndex)
{
    auto& impl = *impl_;
    if (impl.health != HostHealth::Healthy)
    {
        return impl.terminal("present");
    }
    HostStatus injected = HostStatus::Ok;
    if (impl.takeFault(HostOperation::Present, injected))
    {
        HostResult result;
        result.status    = injected;
        result.operation = "present (injected)";
        if (impl.api == PlumeApi::Vulkan)
        {
            return impl.checked(result, "a present failed");
        }
        impl.observe(HostOperation::Present, result);
        return result;
    }
    plume::RenderCommandSemaphore* release[] = { ReleaseSemaphore(textureIndex) };
    const auto                     presented = impl.swapChain->presentChecked(textureIndex, release[0] ? release : nullptr, release[0] ? 1U : 0U);
    impl.presentPending                      = true;
    impl.everUsed                            = true;
    impl.frameLatencyReady                   = false;
    auto result                              = MapPresentResult(presented, "present");
    if (impl.api == PlumeApi::Vulkan)
    {
        impl.heldImage = -1;
        result         = impl.checked(result, "a present failed");
        if (impl.stopped())
        {
            return result;
        }
        auto& chain = impl.vulkanChain();
        if (chain.presentFencesEnabled())
        {
            if (!chain.pollPresentFences())
            {
                return impl.failedResult("a present fence could not be polled");
            }
        }
        if (chain.hasUnprovenPresents())
        {
            result = impl.failedResult("a present could not be proven complete");
        }
        else if (result.status == HostStatus::OutOfDate)
        {
            impl.resizeNeeded = true;
        }
        else if (impl.resizeNeeded && result.Ok())
        {
            result.status = HostStatus::OutOfDate;
        }
        return result;
    }
    impl.observe(HostOperation::Present, result);
    return result;
}

HostResult PlumeHost::ResizeSwapChain(OperationDeadline& deadline, SurfaceExtent& actual, bool& performed)
{
    auto& impl = *impl_;
    performed  = false;
    if (impl.health != HostHealth::Healthy)
    {
        return impl.terminal("resize swap chain");
    }
#if defined(_WIN32)
    RECT client{};
    if (!GetClientRect(impl.swapChain->getWindow(), &client) || client.right <= client.left || client.bottom <= client.top)
    {
        HostResult skipped;
        skipped.status    = HostStatus::Ok;
        skipped.operation = "resize swap chain";
        return skipped;
    }
#endif
    if (impl.api == PlumeApi::Vulkan)
    {
        if (auto quiet = impl.quiesceForResize(deadline); !quiet.Ok())
        {
            return quiet;
        }
    }
    else if (auto drained = Drain(deadline); !drained.Ok())
    {
        return drained;
    }
    if (impl.api != PlumeApi::Vulkan)
    {
        impl.framebuffers.clear();
    }
    HostResult result;
    result.operation = "resize swap chain";
    if (impl.beforeResize)
        std::exchange(impl.beforeResize, {})();
    const auto resized = impl.resizeChecked();
    result.nativeCode  = resized.nativeCode;
    switch (resized.status)
    {
        case plume::RenderResizeStatus::RESIZED:
            break;
        case plume::RenderResizeStatus::ZERO_AREA:
            if (impl.api == PlumeApi::Vulkan || impl.createFramebuffers())
                result.status = HostStatus::Ok;
            else
                impl.failStop("the framebuffers could not be rebuilt");
            return result;
        case plume::RenderResizeStatus::DEVICE_LOST:
            result.status = HostStatus::DeviceLost;
            if (impl.api == PlumeApi::Vulkan)
            {
                impl.failStop("the swap chain resize reported device loss");
            }
            impl.raise(HostHealth::DeviceLost);
            return result;
        default:
            impl.failStop("the swap chain could not be resized");
            return result;
    }
    if (!impl.syncReleaseSemaphores() || !impl.createFramebuffers())
    {
        impl.failStop("the semaphores or framebuffers could not be rebuilt");
        return result;
    }
    if (impl.api == PlumeApi::Vulkan)
    {
        auto& chain = impl.vulkanChain();
        chain.collectRetired(true);
        if (chain.retiredSwapChainCount() != 0)
        {
            impl.failStop("the replaced swap chain could not be proven free");
            return result;
        }
    }
    impl.resizeNeeded = false;
    actual.width      = impl.swapChain->getWidth();
    actual.height     = impl.swapChain->getHeight();
    performed         = true;
    result.status     = HostStatus::Ok;
    return result;
}

std::uint32_t PlumeHost::PresentInterval() const noexcept
{
    if (impl_->api == PlumeApi::Vulkan)
    {
        return 0U;
    }
#if !defined(_WIN32)
    return 0U;
#else
    const auto& chain = static_cast<const plume::D3D12SwapChain&>(*impl_->swapChain);
    return (chain.isVsyncEnabled() && !chain.desc.enablePresentWait) ? 1U : 0U;
#endif
}

HostHealth PlumeHost::Health() const noexcept
{
    return impl_->health;
}

bool PlumeHost::RetainsOwnership() const noexcept
{
    const auto health = impl_->health.load();
    if (impl_->api == PlumeApi::Vulkan)
    {
        const bool pending = impl_->presentPending || std::any_of(impl_->slots.begin(), impl_->slots.end(), [](const Impl::Slot& slot)
                                                                  {
                                                                      return slot.inFlight;
                                                                  });
        if (impl_->stopped() || pending)
        {
            return true;
        }
    }
    return health == HostHealth::Unproved || (health == HostHealth::DeviceLost && !impl_->deviceRemoved());
}

void PlumeHost::FinalizeDrain(bool drained) noexcept
{
    if (impl_->deviceRemoved())
        impl_->health.store(HostHealth::DeviceLost);
    else if (impl_->stopped())
        return;
    else if (!drained || RetainsOwnership())
        impl_->health.store(HostHealth::Unproved);
}

void PlumeHost::NoteDeviceLost() noexcept
{
    if (impl_->api == PlumeApi::Vulkan)
    {
        impl_->failStop("device loss was observed");
    }
    impl_->raise(HostHealth::DeviceLost);
}

void PlumeHost::NoteUnproved() noexcept
{
    impl_->raise(HostHealth::Unproved);
}

void PlumeHost::NoteFailed() noexcept
{
    impl_->raise(HostHealth::Failed);
}

bool PlumeHost::PollDeviceLost() noexcept
{
    if (impl_->deviceRemoved())
    {
        NoteDeviceLost();
    }
    return impl_->health == HostHealth::DeviceLost;
}

void PlumeHost::beforeResizeForTesting(std::function<void()> callback)
{
    impl_->beforeResize = std::move(callback);
}

void PlumeHost::InjectFault(HostOperation operation, HostStatus status, std::uint32_t skip) noexcept
{
    impl_->fault = { true, operation, status, skip };
}

} // namespace rerevved::gpu
