#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "gpu/plume/native_plume_admission.h"
#include "gpu/present/native_output_lease.h"
#include "native_draw_replay.h"
#include "native_frame_replay.h"
#include "native_gpu_timeline.h"
#include "native_graphics_device.h"
#include "native_render_frame.h"

namespace rex::ui
{

class Window;

}

struct ID3D12Device;
struct ID3D12Resource;
struct ID3D12Fence;
struct ID3D12CommandQueue;
struct ID3D12CommandList;
struct ID3D12GraphicsCommandList;
struct D3D12_SHADER_RESOURCE_VIEW_DESC;
struct D3D12_SAMPLER_DESC;
struct D3D12_GRAPHICS_PIPELINE_STATE_DESC;

namespace rex::ui::d3d12
{

class GpuGuestOutputTicket;

}

namespace rerevved::gpu
{

namespace detail
{

struct NativeRenderFrameTestAccess;

// index is the descriptor position relative to the draw's view region for a view and to the sampler heap
// for a sampler; resource is null for a null cube view and a sampler.
struct NativeDescriptorWrite
{
    enum class Kind : std::uint8_t
    {
        TextureView,
        CubeView,
        NullCubeView,
        Sampler,
        HelperView
    };

    Kind                                   kind     = Kind::TextureView;
    std::uint32_t                          index    = 0;
    ID3D12Resource*                        resource = nullptr;
    const D3D12_SHADER_RESOURCE_VIEW_DESC* view     = nullptr;
    const D3D12_SAMPLER_DESC*              sampler  = nullptr;
};

struct NativeTextureCreation
{
    std::uint32_t dimension = 0, height = 0, depthOrArraySize = 0, mipLevels = 0, format = 0, sampleCount = 0, sampleQuality = 0, layout = 0, flags = 0;
    std::uint64_t alignment = 0, width = 0;
    std::uint32_t heapType = 0, heapCpuPageProperty = 0, heapMemoryPoolPreference = 0, heapCreationNodeMask = 0, heapVisibleNodeMask = 0, heapFlags = 0;
    std::uint32_t initialState = 0, initialLayout = 0;
    bool          enhanced      = false;
    bool          hasClearValue = false;
    std::uint32_t clearFormat   = 0;
    float         clearColor[4]{};
    float         clearDepth    = 0;
    std::uint32_t clearStencil  = 0;
    std::uint32_t castableCount = 0;
    std::uint32_t castable[4]{};
};

struct NativeBufferCreation
{
    std::uint32_t dimension = 0, height = 0, depthOrArraySize = 0, mipLevels = 0, format = 0, sampleCount = 0, sampleQuality = 0, layout = 0, flags = 0;
    std::uint64_t alignment = 0, width = 0;
    std::uint32_t heapType = 0, heapCpuPageProperty = 0, heapMemoryPoolPreference = 0, heapCreationNodeMask = 0, heapVisibleNodeMask = 0, heapFlags = 0;
    std::uint32_t initialState = 0;
};

// textureCount of a pipeline no draw root signature belongs to.
inline constexpr std::uint32_t kNativeHelperPipeline = 0xFFFFFFFFU;

// Test tap on every owner command list a renderer creates: wrap returns a forwarding list (or null) and unwrap maps it back
// before submission; the other callbacks run on the recording or creating thread. The hook and its user must outlive every
// renderer created while it was installed, even after it is replaced or cleared.
struct NativeCommandListHook
{
    ID3D12GraphicsCommandList* (*wrap)(void* user, ID3D12GraphicsCommandList* list)                                 = nullptr;
    ID3D12CommandList* (*unwrap)(void* user, ID3D12GraphicsCommandList* list)                                       = nullptr;
    void (*submitted)(void* user, ID3D12GraphicsCommandList* list)                                                  = nullptr;
    void (*descriptorWritten)(void* user, const NativeDescriptorWrite& write)                                       = nullptr;
    void (*pipelineCreated)(void* user, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, std::uint32_t textureCount) = nullptr;
    void (*textureCreated)(void* user, const NativeTextureCreation& created)                                        = nullptr;
    void (*bufferCreated)(void* user, const NativeBufferCreation& created)                                          = nullptr;
    void (*signaled)(void* user, ID3D12CommandQueue* queue, ID3D12Fence* fence, std::uint64_t value)                = nullptr;
    void* user                                                                                                      = nullptr;
};

void                         SetNativeCommandListHookForTesting(const NativeCommandListHook* hook);
const NativeCommandListHook* NativeCommandListHookForTesting();

inline void ReportNativePipelineCreated(const NativeCommandListHook* tap, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, std::uint32_t textureCount)
{
    if (tap && tap->pipelineCreated)
        tap->pipelineCreated(tap->user, desc, textureCount);
}

} // namespace detail

using NativeGpuOutputPublisher = std::function<std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket>(ID3D12Resource*, ID3D12Fence*, std::uint64_t)>;

struct NativeDrawStreamOutput
{
    // The stream owns the copied B10G10R10X2 table through native completion.
    // At least a fresh output path or returned output must be requested.
    std::filesystem::path          outputPath;
    std::array<std::uint32_t, 256> gammaTable{};
    bool                           returnResolvedOutput = false;
};

#if REREVVED_DEVELOPER
struct NativeAttachmentMissShape
{
    std::uint32_t                width = 0, height = 0, samples = 0, format = 0, flags = 0;
    bool                         castable = false;
    std::uint64_t                misses   = 0;
    std::array<std::uint64_t, 9> gaps{};
};
#endif

struct NativeTextureTableTraceEntry
{
    const void*                  samplers = nullptr;
    const void*                  table    = nullptr;
    std::uint32_t                count    = 0;
    std::array<std::uint64_t, 8> serials{};
    std::uint64_t                viewHash                                              = 0;
    bool                         operator==(const NativeTextureTableTraceEntry&) const = default;
};

struct NativeDrawReplayCacheStats
{
    std::uint64_t helperShaderCompilations    = 0;
    std::uint64_t rootSignatureCreations      = 0;
    std::uint64_t pipelineCreations           = 0;
    std::uint64_t descriptorHeapCreations     = 0;
    std::uint64_t immutableConstantCreations  = 0;
    std::uint64_t outputBundleCreations       = 0;
    std::uint64_t outputBundleReuses          = 0;
    std::uint64_t drawUploadCreations         = 0;
    std::uint64_t drawUploadReuses            = 0;
    std::uint64_t textureCreations            = 0;
    std::uint64_t textureReuses               = 0;
    std::uint64_t textureUploadCreations      = 0;
    std::uint64_t textureUploadReuses         = 0;
    std::uint64_t colorTargetCreations        = 0;
    std::uint64_t colorTargetReuses           = 0;
    std::uint64_t depthTargetCreations        = 0;
    std::uint64_t depthTargetReuses           = 0;
    std::uint64_t frameAttachmentReuses       = 0;
    std::uint64_t frameAttachmentByteBound    = 0;
    std::uint64_t texturePayloadReuses        = 0;
    std::uint64_t texturePayloadBytes         = 0;
    std::uint64_t texturePreparationCreations = 0;
    std::uint64_t textureVersionReuses        = 0;
    std::uint64_t descriptorReuses            = 0;
    std::uint64_t textureContentReuses        = 0;
    std::uint64_t ownedChargeBytes = 0, ownedChargePeakBytes = 0;
    std::uint64_t attachmentPoolMisses = 0, attachmentPoolEvictedBytes = 0;
    std::uint64_t attachmentPoolAgeEvictions = 0, attachmentPoolReleaseEvictions = 0, attachmentPoolIdlePeakBytes = 0;
    std::uint64_t frameCommandOwners          = 0;
    std::uint64_t attachmentRetainedPeakBytes = 0;
#if REREVVED_DEVELOPER
    // Attachment miss gaps count frames since return; new marks a shape never
    // taken back.
    static constexpr std::array<const char*, 4>            kAttachmentTakeSites{ "clear_color", "clear_depth", "replay_color", "replay_depth" };
    static constexpr std::array<const char*, 9>            kAttachmentMissGaps{ "0", "1", "2_3", "4_7", "8_15", "16_31", "32_63", "64", "new" };
    std::array<std::uint64_t, kAttachmentTakeSites.size()> attachmentSiteMisses{};
    std::array<NativeAttachmentMissShape, 8>               attachmentMissShapes{};
    std::uint64_t                                          attachmentMissUntracked = 0, attachmentMissFrames = 0;
#endif
    std::uint64_t uploadPoolHits = 0, uploadPoolCreations = 0, uploadPoolEvictions = 0;
    std::uint64_t uploadPoolIdleBytes = 0, uploadPoolLiveBytes = 0;
    std::uint64_t texturePoolHits = 0, texturePoolEvictions = 0, texturePoolIdleBytes = 0, texturePoolPendingBytes = 0;
    std::uint64_t attachmentPoolHits = 0, attachmentPoolEvictions = 0, attachmentPoolIdleBytes = 0;
    std::uint64_t resolvePoolHits = 0, resolvePoolEvictions = 0, resolvePoolIdleBytes = 0, resolvePoolPendingBytes = 0;
    std::uint64_t readbackCreations = 0, readbackPoolHits = 0, readbackPoolEvictions = 0, readbackPoolIdleBytes = 0, readbackPoolPendingBytes = 0;
    std::uint64_t surfaceTextureCreations = 0, surfaceTextureDestroys = 0, surfacePoolHits = 0, surfacePoolReturns = 0, surfacePoolEvictions = 0, surfacePoolIdleBytes = 0, surfacePoolPendingBytes = 0;
    std::uint64_t versionTextureHits = 0, versionTextureUploads = 0, versionTextureEvictions = 0, versionTextureBytes = 0;
    std::uint64_t poolFrameTicks = 0;
    std::uint64_t samplerTables = 0, samplerTableHits = 0, samplerTableFlushes = 0;
};

struct NativeDrawReplayCounts
{
    std::uint64_t recordedDraws    = 0;
    std::uint64_t queueSubmissions = 0;
    std::uint64_t chunkSubmissions = 0;
};

#if REREVVED_DEVELOPER
struct NativeDrawReplayTimingStats
{
    std::uint64_t                                      recordedDraws            = 0;
    std::uint64_t                                      queueSubmissions         = 0;
    std::uint64_t                                      recordingNanoseconds     = 0;
    std::uint64_t                                      fenceWaitNanoseconds     = 0;
    std::uint64_t                                      textureUploadNanoseconds = 0;
    std::uint64_t                                      drawUploadNanoseconds    = 0;
    std::uint64_t                                      pipelineNanoseconds      = 0;
    std::uint64_t                                      chunkSubmissions         = 0;
    std::uint64_t                                      surfaceConversions = 0, surfaceConversionNanoseconds = 0;
    static constexpr std::uint32_t                     kRecordingSampleEvery = 64;
    static constexpr std::array<const char*, 11>       kRecordingPhases{ "setup", "textures", "texture_compare", "texture_upload", "texture_retain", "samplers", "draw_upload", "views", "pipeline", "draw", "tail" };
    std::array<std::uint64_t, kRecordingPhases.size()> recordingPhaseNanoseconds{};
    static constexpr std::array<const char*, 3>        kDrawUploadKinds{ "constants", "vertex", "index" };
    std::array<std::uint64_t, kDrawUploadKinds.size()> drawUploadBytes{};
    std::uint64_t                                      texturePrepareNanoseconds = 0;
    static constexpr std::array<const char*, 22>       kStreamStages{ "other", "retire", "admission", "frame_setup", "attachments", "cpu_textures", "uploads", "acquire", "draw", "clears", "resolves", "submit", "present", "wait", "post", "idle", "readbacks", "prefix", "export", "pass_loop", "forecast", "idle_gpu" };
    std::array<std::uint64_t, kStreamStages.size()>    streamStageNanoseconds{};
    std::array<std::uint64_t, kStreamStages.size()>    streamStageSlotWaitNanoseconds{};
    std::array<std::uint64_t, kStreamStages.size()>    streamStageFenceWaitNanoseconds{};
    static constexpr std::array<const char*, 5>        kUploadSplits{ "constants", "diagnostics", "residency", "vertex", "index" };
    std::array<std::uint64_t, kUploadSplits.size()>    uploadSplitNanoseconds{};
    static constexpr std::array<const char*, 14>       kBindKinds{ "viewport", "scissor", "root_signature", "pipeline", "render_targets", "stencil_ref", "topology", "vertex_buffer", "index_buffer", "cbv_vertex", "cbv_pixel", "cbv_shared", "texture_table", "sampler_table" };
    std::array<std::uint64_t, kBindKinds.size()>       bindCounts{}, bindRepeats{}, bindSkips{};
    std::uint64_t                                      pipelineLookups = 0, pipelineLookupSteps = 0;
    std::uint64_t                                      gpuNanoseconds = 0, gpuSubmissions = 0, gpuFrames = 0;
    static constexpr std::array<const char*, 7>        kTextureOutcomes{ "repeat", "match", "frame", "new", "changed", "unretained", "uncached" };
    static constexpr std::size_t                       kFirstUploadOutcome = 3;
    std::array<std::uint64_t, kTextureOutcomes.size()> textureOutcomes{}, textureOutcomeBytes{};
    std::uint64_t                                      streamQueueWaits = 0, streamQueueWaitNanoseconds = 0;
    std::array<std::uint64_t, 3>                       streamQueueCauseWaits{}, streamQueueCauseNanoseconds{};
    std::uint64_t                                      streamQueuePeakRequests = 0, streamQueuePeakTerminals = 0;
    static constexpr std::array<const char*, 6>        kSlotHolds{ "recording_terminal", "recording_packet", "slot_terminal", "slot_packet", "queued_terminals", "queued_packets" };
    std::array<std::uint64_t, kSlotHolds.size()>       streamSlotHolds{};
    NativePlumeSlotReleaseStats                        plumeSlotRelease;
    std::uint64_t                                      streamFutureWaits = 0, streamFutureWaitNanoseconds = 0;
    std::uint64_t                                      streamBusyNanoseconds   = 0;
    std::uint64_t                                      completionGpuWakes      = 0;
    std::uint64_t                                      completionOtherNotifies = 0;
    std::uint32_t                                      streamThreadId          = 0;
    std::array<std::uint64_t, 2>                       residentGeometryBytes{};
    static constexpr std::array<const char*, 3>        kConstantStages{ "vertex", "pixel", "shared" };
    std::array<std::uint64_t, kConstantStages.size()>  constantRepeatPreviousBytes{}, constantRepeatChunkBytes{};
    std::uint64_t                                      textureDescriptorReuses = 0, textureSrvWrites = 0, rtvWrites = 0, srvTableReuses = 0;
    std::uint64_t                                      textureSetMemoHits = 0;
    std::uint64_t                                      forecastVerified = 0, forecastMismatches = 0;
    std::uint64_t                                      attachmentCreations = 0, attachmentCreateNanoseconds = 0;
    static constexpr std::array<const char*, 10>       kResidentFallbackReasons{ "outside_frame", "owner", "bounds", "generation", "mutated", "cap", "records", "allocation", "scheduling", "disabled_after_init_failure" };
    std::uint64_t                                      residentHits = 0, residentBytesAvoided = 0, residentMisses = 0, residentCopyBytes = 0, residentFallbacks = 0;
    std::array<std::uint64_t, 10>                      residentFallbackReasons{};
    std::uint64_t                                      residentEvictions = 0, residentExpiries = 0, residentClears = 0, residentUploadFailures = 0, residentInitFailures = 0;
    std::uint64_t                                      residentBytes = 0, residentEntries = 0, residentPayloadBytes = 0, residentRetiredBytes = 0;
    std::uint64_t                                      residentIndexHits = 0, residentIndexBytesAvoided = 0, residentIndexMisses = 0, residentIndexCopyBytes = 0, residentIndexFallbacks = 0;
    std::array<std::uint64_t, 10>                      residentIndexFallbackReasons{};
    std::uint64_t                                      residentIndexEvictions = 0, residentIndexExpiries = 0, residentIndexClears = 0, residentIndexUploadFailures = 0, residentIndexInitFailures = 0;
    std::uint64_t                                      residentIndexBytes = 0, residentIndexEntries = 0, residentIndexPayloadBytes = 0, residentIndexRetiredBytes = 0;
};
#endif

class NativeRenderFrameTextureVersion
{
public:
    NativeRenderFrameTextureVersion(const NativeRenderFrameTextureVersion&)            = delete;
    NativeRenderFrameTextureVersion& operator=(const NativeRenderFrameTextureVersion&) = delete;

private:
    friend class NativeRendererD3D12;
    friend struct detail::NativeRenderFrameTestAccess;
    NativeRenderFrameTextureVersion() = default;
    struct Impl;
    std::shared_ptr<Impl> impl;
};

class NativeRenderFrameTicket
{
public:
    std::shared_future<NativeDrawReplayResult> Recording() const
    {
        return recording;
    }

    std::shared_future<NativeDrawReplayResult> Completion() const
    {
        return completion;
    }

    std::shared_ptr<const NativeRenderFrameTextureVersion> Export(std::uint64_t persistentKey) const;

private:
    friend class NativeRendererD3D12;
    friend struct detail::NativeRenderFrameTestAccess;
    NativeRenderFrameTicket() = default;
    std::shared_future<NativeDrawReplayResult>                                      recording;
    std::shared_future<NativeDrawReplayResult>                                      completion;
    mutable std::mutex                                                              exportMutex;
    std::map<std::uint64_t, std::shared_ptr<const NativeRenderFrameTextureVersion>> exports;
};

// Waits on the fence's completion event until it reaches value or the
// deadline passes, and returns its completed value; UINT64_MAX after device
// removal, which also ends the wait. Polls if no event can be armed.
std::uint64_t WaitStreamFence(ID3D12Fence* fence, std::uint64_t value, std::chrono::steady_clock::time_point deadline);

class D3D12GpuTimeline final : public NativeGpuTimeline
{
public:
    // Adopts a reference the caller added, as AcquireStreamFence hands one out.
    explicit D3D12GpuTimeline(ID3D12Fence* fence) noexcept;
    ~D3D12GpuTimeline() override;
    D3D12GpuTimeline(const D3D12GpuTimeline&)            = delete;
    D3D12GpuTimeline& operator=(const D3D12GpuTimeline&) = delete;

    std::uint64_t Completed() const override;
    std::uint64_t Wait(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const override;

    ID3D12Fence* Fence() const noexcept
    {
        return fence_;
    }

private:
    ID3D12Fence* fence_;
};

inline NativeGraphicsDevice D3D12GraphicsDevice(ID3D12Device* device, ID3D12CommandQueue* queue = nullptr) noexcept
{
    return { NativeGraphicsBackend::D3D12, device, queue };
}

class NativeRendererD3D12
{
public:
    static constexpr std::size_t MaxPendingGpuOutputs = 2;
    // At queue depth 1 requests wait for drain; depth 2 permits one queued
    // recording and a third waits before image reads.
    static constexpr std::size_t kDrawStreamQueueDepth = 2;
    static void                  SetDefaultDrawStreamQueueDepth(std::size_t depth) noexcept;
    static void                  SetDefaultDirectStream(bool enabled) noexcept;
    // Terminal frames a direct stream started after this call holds at once,
    // clamped to 1..4; 2 until set.
    static void SetDefaultDirectHeldTerminals(std::size_t count) noexcept;
    // Frame command owners of renderers created after this call: 0 keeps the
    // built-in 2, any other value is clamped to 2..4.
    static void SetDefaultFrameCommandOwners(std::uint32_t count) noexcept;
    // Called from the stream's threads each time a request's recording or
    // completion result settles; it must be cheap and must not enter the renderer.
    void SetCompletionNotify(std::function<void()> notify);
    enum class GpuOutputStatus
    {
        Pending,
        Completed,
        Canceled,
        Failed
    };

    NativeRendererD3D12();
    ~NativeRendererD3D12();

    NativeRendererD3D12(const NativeRendererD3D12&)            = delete;
    NativeRendererD3D12& operator=(const NativeRendererD3D12&) = delete;

    bool Initialize(rex::ui::Window& window);
    // Process startup only: enabling the debug layer after device creation
    // removes existing D3D12 devices. Live callers inherit the host's settings.
    static void ConfigureReplayDiagnostics();
    // The peak fields read and reset their counters, so one caller polls it.
    NativeDrawReplayCacheStats ReplayCacheStats() const noexcept;
    NativeDrawReplayCounts     ReplayCounts() const noexcept;
#if REREVVED_DEVELOPER
    NativeDrawReplayTimingStats ReplayTimingStats() const noexcept;
    bool                        gpuTimeQueriesCreatedForTesting() const noexcept;
#endif
    NativeDrawReplayResult ReplayOffscreen(const NativeDrawReplayRecipe& recipe);
    NativeDrawReplayResult ReplayFrame(NativeFrameReplayRecipe recipe);
#if REREVVED_DEVELOPER
    void SetPipelineTiming(bool enabled) noexcept;
#endif
    // Lifecycle operations stay owner-serialized.
    bool                   StartDrawStream(std::string& error, ID3D12Device* sharedDevice = nullptr, NativeGpuOutputPublisher publisher = {});
    bool                   AwaitGpuOutput(std::string& error, std::uint64_t* copyFenceValue = nullptr);
    static GpuOutputStatus PollGpuOutput(const std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket>& ticket, std::uint64_t* copyFenceValue = nullptr);
    static bool            AwaitGpuOutput(const std::shared_ptr<rex::ui::d3d12::GpuGuestOutputTicket>& ticket, std::string& error, std::uint64_t* copyFenceValue = nullptr);
    // Starts the same stream for a title-owned host. The publisher runs once per
    // frame after actual native completion and returns the lease whose
    // retirement releases the output slot; it replaces the SDK ticket path.
    bool                   StartTitleDrawStream(std::string& error, const NativeGraphicsDevice& sharedDevice, NativeTitleOutputPublisher publisher);
    static GpuOutputStatus PollGpuOutput(const std::shared_ptr<NativeOutputLease>& lease, std::uint64_t* copySubmissionId = nullptr);
    static bool            AwaitGpuOutput(const std::shared_ptr<NativeOutputLease>& lease, std::string& error, std::uint64_t* copySubmissionId = nullptr);
    // Takes owned draws, blocks through native completion, and optionally writes two RGBA8 sample planes
    // plus a packed R10G10B10A2 output selected by the caller's copied gamma table;
    // SubmitDrawFrame and Shutdown may run concurrently, with shutdown draining or cancelling the waiter.
    NativeDrawReplayResult SubmitDrawFrame(
        std::vector<NativeDrawReplayRecipe>   draws,
        const std::filesystem::path&          sampleOutputPath = {},
        std::optional<NativeDrawStreamOutput> output           = std::nullopt);
    NativeDrawReplayResult SubmitRenderFrame(NativeRenderFrame frame);
    // Recording proves submission; Completion proves the actual terminal fence.
    bool QueueRenderFrame(NativeRenderFrame frame, std::shared_ptr<NativeRenderFrameTicket>& ticket, std::string& error);
    void RequestDrawStreamStop();
    bool RecordRenderFramePrefix(NativeRenderFrame prefix, std::string& error);
    bool AppendRenderFramePasses(NativeRenderFrame passes, std::string& error);
    bool QueueRenderFramePasses(NativeRenderFrame passes, std::shared_future<NativeDrawReplayResult>& recording, std::string& error);
    bool Resize(std::uint32_t width, std::uint32_t height);
    void Shutdown();

    bool Initialized() const noexcept;
    bool CastableGuestWordTextures() const noexcept;
    // The started stream's queue fence with a reference added for the caller,
    // who releases it; null before a successful start. Take it before Shutdown.
    // It reports UINT64_MAX once the device is removed.
    ID3D12Fence*                       AcquireStreamFence() const;
    std::shared_ptr<NativeGpuTimeline> AcquireStreamTimeline() const;

private:
    friend struct detail::NativeRenderFrameTestAccess;
    ID3D12CommandQueue* commandQueueForTesting() const noexcept;
    void                beforeRequestForTesting(std::function<void()> callback);
    std::size_t         stagedImportCountForTesting() const;
    std::uint64_t       joinOwnedWalksForTesting() const noexcept;
    std::uint64_t       ownedWalksForTesting() const noexcept;
    static std::size_t  frameCommandDrawsForTesting() noexcept;
    std::uint64_t       checkedResourceStorageForTesting() const;
    std::uint64_t       retainedUploadStorageForTesting() const;
    bool                startDrawStream(std::string& error, const NativeGraphicsDevice& sharedDevice, NativeGpuOutputPublisher publisher, NativeTitleOutputPublisher titlePublisher);
    bool                submitRenderFramePasses(NativeRenderFrame passes, bool allowAppend, std::string& error);
    bool                queueRenderFramePasses(NativeRenderFrame passes, bool allowAppend, std::shared_future<NativeDrawReplayResult>& recording, std::string& error);
    void                rendererThreadMain(std::uintptr_t nativeWindow,
                                           std::uint32_t  width,
                                           std::uint32_t  height);
    void                headlessReplayThreadMain(NativeDrawReplayRecipe               recipe,
                                                 std::promise<NativeDrawReplayResult> result);
    void                drawStreamThreadMain();
    void                frameReplayThreadMain(NativeFrameReplayRecipe              recipe,
                                              std::promise<NativeDrawReplayResult> result);
    void                handleRendererFailure();

    std::shared_ptr<const void> completedTextureForTesting(const std::shared_ptr<const NativeRenderFrameTextureVersion>& version,
                                                           ID3D12Resource*&                                              resource) const;
    // Every pooled upload buffer, idle or leased, each with a reference added
    // for the caller, who releases it.
    std::vector<ID3D12Resource*>          uploadPoolBuffersForTesting() const;
    std::uint64_t                         retainedTextureStorageForTesting(bool attachments) const;
    std::vector<ID3D12Resource*>          pooledTexturesForTesting() const;
    std::shared_ptr<const void>           storedSurfaceForTesting(std::uint64_t key, ID3D12Resource*& resource) const;
    std::vector<ID3D12Resource*>          versionTexturesForTesting() const;
    ID3D12Resource*                       versionTextureForTesting(const NativeDrawReplayTextureVersion* version) const;
    void                                  seamAttachmentBytesForTesting(std::uint64_t bytes);
    void                                  seamOwnedBytesForTesting(std::uint64_t bytes);
    void                                  seamHeapBytesForTesting(std::uint64_t bytes);
    void                                  seamRetiredDeleterForTesting(bool paused);
    std::pair<std::size_t, std::uint64_t> retiredBacklogForTesting() const;
    void                                  seamVersionTextureBytesForTesting(std::uint64_t bytes);
    // Keeps at most `entries` stored versions, evicting the least recently used; 0 is no limit.
    void setVersionTextureEntryLimitForTesting(std::size_t entries);
    void setVersionTextureStoreForTesting(bool enabled);

    void                                                 setTextureTableTraceForTesting(bool enabled);
    std::vector<NativeTextureTableTraceEntry>            textureTableTraceForTesting() const;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> textureUploadTraceForTesting() const;
    std::vector<std::pair<const void*, std::uint64_t>>   versionTextureUseForTesting() const;
    void                                                 setSurfacePoisonForTesting(bool poison);
    // Overrides whether admission takes typed guest-word views, until restart.
    void                                    setCastableGuestWordsForTesting(bool castable);
    std::pair<std::uint64_t, std::uint64_t> directChargesForTesting() const noexcept;
    std::array<std::uint64_t, 3>            directPersistentForTesting() const noexcept;
    // Residency counters cover live keys, pending references, chunk footprints,
    // transitions, admissions, and seam entries; UINT64_MAX means no seam yet.
    std::uint64_t vertexResidencyEntriesForTesting() const noexcept;
    std::uint64_t vertexResidencyPendingForTesting() const noexcept;
    std::uint64_t vertexResidencyRetiredBytesForTesting() const noexcept;
    std::uint64_t vertexResidencyAllocatedBytesForTesting() const noexcept;
    std::uint64_t vertexResidencySwapForTesting() const noexcept;
    std::uint64_t vertexResidencyBarriersForTesting() const noexcept;
    std::uint64_t vertexResidencyPreBarriersForTesting() const noexcept;
    std::uint64_t vertexResidencyAdmissionsForTesting() const noexcept;
    std::uint64_t vertexResidencySeamEntriesForTesting(int seam) const noexcept;
    // AddRef'd resident chunks, whose release the caller owns.
    std::vector<ID3D12Resource*> vertexResidencyChunksForTesting() const;
    // Residency faults 1-2 fail metadata/chunk setup; 3-5 fail
    // staging/close/signal, 6 scheduling, 7 clears keys, 8 throws on the next
    // draw.
    void          setVertexResidencyFaultForTesting(int fault);
    std::uint64_t vertexResidencyOwnedBytesForTesting() const;
#if REREVVED_DEVELOPER
    std::unique_lock<std::mutex> replayTimingLockForTesting();
#endif

    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace rerevved::gpu
