#pragma once

#include "gpu/d3d12/native_gpu_timeline.h"
#include "gpu/d3d12/native_index_residency.h"
#include "gpu/d3d12/native_render_frame.h"
#include "gpu/d3d12/native_vertex_residency.h"
#include "gpu/plume/native_plume_frame_resources.h"
#include "gpu/plume/native_plume_helpers.h"
#include "gpu/plume/native_plume_recorder.h"
#include "gpu/plume/native_plume_timeline.h"
#include "gpu/present/native_output_lease.h"

#include <plume_render_interface.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rerevved::gpu
{

// Names the part of a frame the Plume executor refuses, or null when the frame passes the
// static checks. A frame it names is refused before any command is recorded; refusals that
// depend on the device come when the frame runs.
const char* NativePlumeFrameRefusal(const NativeRenderFrame& frame);

// The published output texture. It stays in copy-source layout until its lease can be reused.
NativeTextureDesc NativePlumeOutputTextureDesc();

inline constexpr std::size_t kNativePlumeOutputSlots = 2;

// Guest words are castable when the device allows it, so a draw can read them as Rgba8,
// Rgb10a2 or Rg16Float.
NativeTextureDesc NativePlumeFrameTextureDesc(const NativeRenderFrameTexture& texture, bool castable);

// Limits Plume does not promise on every backend. A draw that needs more is refused by name,
// never run with other state.
struct NativePlumeDrawLimits
{
    // 64 KiB, the most D3D12 allows; on Vulkan no more than maxUniformBufferRange.
    std::uint64_t constantWindow = 65536;
    // Plume does not report the Vulkan feature, so it is read from the physical device.
    bool independentBlend = true;
    bool depthClamp       = true;
    // Without it Plume substitutes a 32-bit float depth, which changes precision, ties and the
    // 24-bit words a guest resolves, so depth is refused.
    bool depth24Stencil8 = true;
};

NativePlumeDrawLimits NativePlumeDeviceDrawLimits(plume::RenderDevice& device);

const char* NativePlumeDrawRefusal(const NativeDrawReplayRecipe& recipe, const NativePlumeDrawLimits& limits);

struct NativePlumeQueueDeleter
{
    bool owned = true;

    void operator()(plume::RenderCommandQueue* queue) const
    {
        if (owned)
            delete queue;
    }
};

using NativePlumeQueuePtr = std::unique_ptr<plume::RenderCommandQueue, NativePlumeQueueDeleter>;

struct NativePlumeExecutorOptions
{
    NativePlumeFrameResourcesOptions resources;
    // Borrowed: must outlive the executor, which never destroys it. The Vulkan session passes the
    // host's queue so the presenter's work and the producer's share one submission order.
    plume::RenderCommandQueue*           sharedQueue = nullptr;
    std::optional<NativePlumeDrawLimits> drawLimits;
    // Execute waits for the oldest batch when this many are in flight.
    std::size_t maxInFlight = 3;
    // Bounds Execute's wait for the oldest batch and Shutdown's wait for the queue to go idle.
    std::chrono::milliseconds waitTimeout{ 10000 };
    std::uint64_t             readbackPoolFrames   = kPoolIdleFrames;
    bool                      vertexResidency      = true;
    bool                      vertexResidencyExact = false;
    vertex_residency::Limits  vertexResidencyLimits;
    bool                      indexResidency       = true;
    vertex_residency::Limits  indexResidencyLimits = vertex_residency::IndexLimits(1);
    // Honoured on a Vulkan device only, as is resources.viewCache.
    bool framebufferDedupe = false;
    // Notes each guest pipeline the stream builds until AttachPipelinePrecache hands the notes to its recording.
    bool pipelineLog = false;
};

struct NativePlumeFrameOutcome
{
    bool        success = false;
    std::string error;
    // The submitted timeline value, including on failure.
    std::uint64_t value = 0;
    // Token of the published GPU output; zero when the frame has none.
    std::uint64_t presenterToken = 0;
    // Whole texture of a returnRawOutput frame, linear, rows packed at rawRowPitch bytes. Empty for
    // any other frame and for a failed one.
    std::vector<std::uint8_t> rawOutput;
    std::uint32_t             rawRowPitch = 0;
    // Published output of a returnGpuOutput and returnResolvedOutput frame: 720 packed rows of 1280
    // four-byte texels. Empty for any other frame and for a failed one.
    std::vector<std::uint8_t> resolvedOutput;
};

// The outcome is destroyed when the callback returns, so it may move the output bytes out.
using NativePlumeFrameCompletion = std::function<void(NativePlumeFrameOutcome&)>;

// Resolve readbacks of a prefix packet, by destination texture id.
using NativePlumeRawReadbacks = std::vector<std::pair<std::uint64_t, std::shared_ptr<const NativeRawReadback>>>;

struct NativePlumeSubmission
{
    bool        submitted = false;
    std::string error;
    // Timeline value of the submission; zero unless submitted.
    std::uint64_t value = 0;
    // The cancel hook ended the call: no list of the frame was submitted and no timeline value was taken.
    bool cancelled = false;
    // A handle's Read returns linear texels, rows packed at width * 4 bytes, once the timeline reaches
    // value; it fails before that and after a device loss. After Shutdown it works only if the
    // handle's bytes were preserved.
    NativePlumeRawReadbacks rawReadbacks;
};

inline constexpr const char* kNativePlumeCancelledText = "native plume frame cancelled";

// Asked on the stream thread after the waits for an output slot and for room under the
// in-flight cap, before any list of the frame is submitted. It must not enter the executor
// or throw.
using NativePlumeCancelHook = std::function<bool()>;

class NativePlumeRawReadback;
struct NativePlumeReadbackHub;
class NativePipelinePrecache;
class NativePipelineBuildLog;

struct NativePlumeRetired
{
    std::size_t retired  = 0;
    bool        timedOut = false;
    // The executor cannot retire further work normally.
    bool lost = false;
};

// Where the stream thread's time goes, in the raw stream's stage vocabulary. Wait includes
// timeline and output lease waits; Record excludes Draw, Clears and Resolves.
enum class NativePlumeStage : std::size_t
{
    Other,
    Retire,
    Admission,
    FrameSetup,
    Record,
    Draw,
    Clears,
    Resolves,
    Submit,
    Wait,
    Idle,
    IdleGpu,
    Count
};

inline constexpr std::size_t kNativePlumeStageCount = static_cast<std::size_t>(NativePlumeStage::Count);

// The recording phases of a draw, in the raw stream's kRecordingPhases order.
enum NativePlumePhase : std::size_t
{
    kPlumePhaseSetup,
    kPlumePhaseTextures,
    kPlumePhaseTextureCompare,
    kPlumePhaseTextureUpload,
    kPlumePhaseTextureRetain,
    kPlumePhaseSamplers,
    kPlumePhaseDrawUpload,
    kPlumePhaseViews,
    kPlumePhasePipeline,
    kPlumePhaseDraw,
    kPlumePhaseTail,
    kPlumePhaseCount
};

// The binds of a draw, in the raw stream's kBindKinds order.
inline constexpr std::size_t kNativePlumeBindKinds = 14;

// The raw stream's sampling interval for the draw phase clocks.
inline constexpr std::uint32_t kNativePlumeSampleEvery = 64;

// Filled while SetTiming is on, from the stream thread. One draw in kNativePlumeSampleEvery reads
// the phase clocks and counts for the whole interval; texture upload and pipeline build are
// timed on every one. The draw phases exclude timeline blocks, which fenceWaitNs and Wait hold.
struct NativePlumeTimingStats
{
    std::uint64_t                                     recordingNs = 0, fenceWaitNs = 0, textureUploadNs = 0, drawUploadNs = 0, pipelineNs = 0, pipelines = 0;
    std::array<std::uint64_t, kPlumePhaseCount>       phaseNs{};
    std::array<std::uint64_t, kNativePlumeStageCount> stageNs{};
    // The draw upload by what it does: the three constant blocks, the residency lookup and write, vertex bytes, index bytes.
    std::array<std::uint64_t, 4> uploadSplitNs{};
    std::array<std::uint64_t, 3> uploadBytes{};
    // bindRepeats: equal to the previous draw's in the same list. bindSkips: requests the recorder
    // suppressed because the list already held the value.
    std::array<std::uint64_t, kNativePlumeBindKinds> bindCounts{}, bindRepeats{}, bindSkips{};
    std::uint64_t                                    pipelineLookups = 0, tableAdds = 0, tableReuses = 0, samplerTableAdds = 0, samplerTableReuses = 0;
    std::uint64_t                                    textureSrvWrites = 0, texturesCreated = 0, textureUploadBytes = 0, frameTextureSamples = 0, uploadBuffersCreated = 0;
    // Fallbacks are counted by the raw executor's reasons (vertex_residency::kReasonNames).
    std::uint64_t                                             residentHits = 0, residentBytesAvoided = 0, residentMisses = 0, residentCopyBytes = 0, residentFallbacks = 0;
    std::array<std::uint64_t, vertex_residency::kReasonCount> residentFallbackReasons{};
    std::uint64_t                                             residentIndexHits = 0, residentIndexBytesAvoided = 0, residentIndexMisses = 0, residentIndexCopyBytes = 0, residentIndexFallbacks = 0;
    std::array<std::uint64_t, vertex_residency::kReasonCount> residentIndexFallbackReasons{};
    // Indexed by block: vertex, pixel, shared.
    std::array<std::uint64_t, 3> constantRepeatPreviousBytes{};
};

struct NativePlumeExecutorStats
{
    std::uint64_t framesSubmitted = 0, framesRetired = 0, framesRefused = 0;
    std::uint64_t recordersCreated = 0;
    std::uint64_t texturesTaken    = 0;
    // batchSplits counts split attempts, including ones whose submission failed.
    std::uint64_t batchesSubmitted = 0, batchSplits = 0;
    std::uint64_t drawsRecorded  = 0;
    std::uint64_t textureUploads = 0, textureUploadReuses = 0;
    std::uint64_t resolvesRecorded = 0, surfaceAssemblies = 0, surfaceConversions = 0, surfacesStored = 0, surfacesReleased = 0;
    std::uint64_t outputsRecorded = 0, outputsPublished = 0, outputsRejected = 0;
    std::uint64_t roomWaits           = 0;
    std::uint64_t importsFromRetained = 0;
    std::uint64_t versionTextureHits = 0, textureStoreMatches = 0, versionTextureUploads = 0, versionTextureEvictions = 0, versionTextureBytes = 0;
    // Events are counted whether or not timing is on; the gauges are the fixed chunk footprint, live
    // keys, their payload bytes and the footprint of evicted chunks awaiting safe reuse.
    std::uint64_t residentEvictions = 0, residentExpiries = 0, residentClears = 0, residentInitFailures = 0;
    std::uint64_t residentBytes = 0, residentEntries = 0, residentPayloadBytes = 0, residentRetiredBytes = 0;
    // The table's mode: 0 off, 1 owner, 2 exact.
    std::uint64_t residentMode           = 0;
    std::uint64_t residentIndexEvictions = 0, residentIndexExpiries = 0, residentIndexClears = 0, residentIndexInitFailures = 0, residentIndexUploadFailures = 0;
    std::uint64_t residentIndexBytes = 0, residentIndexEntries = 0, residentIndexPayloadBytes = 0, residentIndexRetiredBytes = 0;
    std::uint64_t resolvedOutputReadbacks = 0, readbackBuffersCreated = 0, readbackPoolHits = 0;
    // Disabling timing preserves accumulated totals.
    NativePlumeTimingStats timing;
};

// Frame executor on one Plume command queue. Calls other than the timeline observers are
// serialized on the stream thread. A recorder forgets its layouts at every batch start, since
// lists share textures; a layout changed through another recorder in a batch must be reset too.
class NativePlumeExecutor final
{
public:
    using Options = NativePlumeExecutorOptions;

    // Null with a refusal names what Plume cannot express; null without one means the device failed.
    // Plume does not synchronize creating or destroying an owned queue with other device users: the
    // owner serializes it with its own queue creation on the shared device.
    static NativePlumeCreated<NativePlumeExecutor> Create(plume::RenderDevice& device, const Options& options = {});

    ~NativePlumeExecutor();

    NativePlumeExecutor(const NativePlumeExecutor&)            = delete;
    NativePlumeExecutor& operator=(const NativePlumeExecutor&) = delete;

    // Call before releasing the device. Waits up to waitTimeout for every submitted batch and runs their
    // completions. False: work could not be proven idle or a readback could not be preserved; resources
    // were leaked and the device must be leaked too. The destructor calls it if the owner did not.
    bool Shutdown();

    bool Leaked() const noexcept
    {
        return leaked_;
    }

    // Records and submits the frame. A submitted frame runs its completion once, in submission order, inline
    // during retirement or failure handling, and may report failure after the GPU finished. The completion
    // and the publisher must not block, throw or re-enter the executor.
    NativePlumeSubmission Execute(const NativeRenderFrame& frame, NativePlumeFrameCompletion completion, NativePlumeCancelHook cancelled = {});

    // Records and submits passes without output that a terminal frame continues. Keeps chain state and may
    // commit surfaces; only a terminal replaces the retained set. The caller has validated the packet
    // against the accumulated prefix state.
    NativePlumeSubmission ExecutePrefix(const NativeRenderFrame& prefix, NativePlumeFrameCompletion completion, NativePlumeCancelHook cancelled = {});

    // A terminal frame has continuedPrefixPasses equal to the passes recorded so far. A failed packet or
    // terminal, or a frame that is not a tail while a chain is open, drops the chain.
    bool PrefixOpen() const noexcept
    {
        return chain_ != nullptr;
    }

    const plume::RenderTexture* RetainedTexture(std::uint64_t key) const noexcept;

    std::size_t RetainedCount() const noexcept
    {
        return retained_.size();
    }

    // Without a publisher a frame with returnGpuOutput is refused. Set it before the first such frame.
    // It runs inline on the thread retiring the frame.
    void SetOutputPublisher(NativeTitleOutputPublisher publisher)
    {
        publisher_ = std::move(publisher);
    }

    // Runs the completions of completed batches, oldest first. With wait, blocks for the oldest until
    // deadline. Observes a device loss even with no batch in flight.
    NativePlumeRetired Retire(bool wait, std::chrono::steady_clock::time_point deadline);

    // Waits for and retires every submitted batch; false on timeout or device loss.
    bool Drain(std::chrono::steady_clock::time_point deadline);

    const void* QueueToken() const noexcept
    {
        return queue_.get();
    }

    // Do not use Timeline, PlumeTimeline, Resources or Queue after Shutdown.
    NativeGpuTimeline& Timeline() noexcept
    {
        return *timeline_;
    }

    NativePlumeTimeline& PlumeTimeline() noexcept
    {
        return *timeline_;
    }

    NativePlumeFrameResources& Resources() noexcept
    {
        return *resources_;
    }

    plume::RenderDevice& Device() noexcept
    {
        return device_;
    }

    plume::RenderCommandQueue& Queue() noexcept
    {
        return *queue_;
    }

    bool Lost() const noexcept
    {
        return lost_ || (resources_ && resources_->Lost());
    }

    std::size_t InFlight() const noexcept
    {
        return inFlight_.size();
    }

    std::size_t       HeldUploadBuffers() const noexcept;
    void              SeamVersionTextureBytes(std::uint64_t bytes) noexcept;
    ResourcePoolStats SeamReadbackPoolStats() const noexcept;
    std::uint64_t     SeamReadbackReturnedBytes() const noexcept;

    const NativePlumeExecutorStats& Stats() const noexcept
    {
        return stats_;
    }

    void SetCallCountsForTest(NativePlumeCallCounts* counts) noexcept;

    // Stream thread, once only. Starts the pool, which the resources ask on a pipeline miss; Shutdown stops
    // it before the resources go. Builds noted by Options::pipelineLog go to its recording.
    void AttachPipelinePrecache(std::shared_ptr<NativePipelinePrecache> precache);

    // Stream thread only.
    void SetTiming(bool enabled) noexcept;

    // Charges the stream thread's time to a stage until it goes out of scope; the stage it interrupts
    // gets none of that time. Does nothing while timing is off.
    class StageScope
    {
    public:
        StageScope(NativePlumeExecutor& executor, NativePlumeStage stage) noexcept;
        ~StageScope();
        StageScope(const StageScope&)            = delete;
        StageScope& operator=(const StageScope&) = delete;

    private:
        NativePlumeExecutor* executor_ = nullptr;
        NativePlumeStage     previous_ = NativePlumeStage::Other;
        bool                 inClock_  = false;
    };

private:
    struct HeldTexture
    {
        NativeTextureDesc     desc;
        NativePlumeTexturePtr texture;
        // Pool charge in bytes; zero lets the pool calculate the texture size.
        std::uint64_t bytes = 0;
    };

    // Shared by the surface store, the retained set and a frame's table; it goes back to the pool when
    // the last of them lets go.
    struct SharedTexture
    {
        NativeTextureDesc     desc;
        NativePlumeTexturePtr texture;
        // What the pool counted it at when it came from there; it goes back at the same count.
        std::uint64_t bytes = 0;
    };

    using Shared = std::shared_ptr<SharedTexture>;

    // Immutable CPU texture version reused by later frames. Verify the ownership control block before
    // reuse: a new version can occupy the same address.
    struct StoredTexture
    {
        std::weak_ptr<const NativeDrawReplayTextureVersion> version;
        NativeTextureDesc                                   desc;
        NativePlumeTexturePtr                               texture;
        // lastValue is kNativeGpuTimelineLost when a list that sampled the texture may have run and cannot
        // be proven.
        std::uint64_t bytes = 0, lastValue = 0, recording = 0;
        // An entry used or staged by the open list is not evicted.
        bool staged = false, open = false;
    };

    using StoredTextures = std::unordered_map<const NativeDrawReplayTextureVersion*, StoredTexture>;

    struct OutputSlot
    {
        NativePlumeTexturePtr texture;
        bool                  pending = false;
        // A publisher was called and has not returned normally; the presenter may still hold the texture.
        bool unproven = false;
        // Protects the texture until the consumer releases it; Shutdown waits for that and leaks the texture
        // when reuse cannot be proven.
        std::shared_ptr<NativeOutputLease> lease;
    };

    struct RawOutputBuffer
    {
        std::unique_ptr<plume::RenderBuffer> buffer;
        std::uint64_t                        bytes = 0, offset = 0;
        std::uint32_t                        rowPitch = 0, width = 0, height = 0;
        // The copy is of the GPU output, whose bytes the outcome returns as resolvedOutput.
        bool resolved = false;
    };

    // A submitted batch. Value zero marks objects a failed submission may have left on the queue; it has
    // no completion. A frame can span several batches and only its last completes.
    struct Pending
    {
        std::uint64_t                                     value = 0;
        bool                                              frame = false;
        std::unique_ptr<NativePlumeFrameRecorder>         recorder;
        NativePlumeFrameCompletion                        completion;
        std::vector<HeldTexture>                          held;
        OutputSlot*                                       output = nullptr;
        bool                                              prefix = false;
        std::unordered_map<std::uint64_t, Shared>         retain;
        std::vector<std::unique_ptr<plume::RenderBuffer>> buffers;
        // The frame holds each readback until it retires, whoever else holds it.
        std::vector<std::shared_ptr<NativePlumeRawReadback>> readbacks;
        RawOutputBuffer                                      rawOutput;
    };

    struct Recording;
    struct Chain;

    NativePlumeExecutor(plume::RenderDevice& device, const Options& options);

    enum class Submission
    {
        Ok,
        // Nothing reached the queue: the caller discards the recording.
        Failed,
        // The outcome is unknown or the device is lost: the list and textures went to a pending entry
        // and the executor is lost.
        Lost
    };

    NativePlumeSubmission                     Run(const NativeRenderFrame& frame, NativePlumeFrameCompletion completion, bool prefix, NativePlumeCancelHook cancelled);
    std::unique_ptr<NativePlumeFrameRecorder> AcquireRecorder();
    bool                                      RecordFrame(const NativeRenderFrame& frame, Recording& recording, std::string& error);
    // preserve: the pass continues the attachments it finds; its first clear does not zero them.
    bool RecordClearPass(const NativeRenderFramePass& pass, bool preserve, Recording& recording, std::string& error);
    bool RecordDrawPass(const NativeRenderFramePass& pass, Recording& recording, std::string& error);
    // reserved: the caller counted the draw's command.
    bool RecordDraw(const NativeRenderFramePass& pass, std::size_t index, bool reserved, Recording& recording, std::string& error);
    // presented: the attachment namespace of the pass under identityAttachments.
    bool PrepareAttachments(const NativeRenderFramePass::Target& target, bool presented, bool preserve, bool needsDepth, Recording& recording, std::string& error);
    bool ResumeAttachments(const NativeRenderFramePass::Target& target, bool presented, Recording& recording, std::string& error);
    bool RecordColorSourcePass(const NativeRenderFramePass& pass, Recording& recording, std::string& error);
    bool SaveColorBits(std::uint32_t sourcePass, Recording& recording, std::string& error);
    bool RestoreColorBits(std::uint32_t sourcePass, Recording& recording, std::string& error);
    bool AddTarget(Recording& recording, std::string& error);
    bool EnsureTarget(Recording& recording, std::string& error);
    // fresh, when given, tells whether the device made the texture rather than the pool.
    plume::RenderTexture* Take(const NativeTextureDesc& desc, Recording& recording, std::string& error, bool* fresh = nullptr);
    Shared                TakeShared(const NativeTextureDesc& desc, Recording& recording, std::string& error);
    plume::RenderTexture* TakeDepth(const NativeRenderFramePass::Target& target, bool presented, Recording& recording, std::string& error);
    // The entry holding exactly this version, or none; an expired version's entry at the same address
    // is evicted first unless the open list uses it.
    StoredTexture* FindStored(const std::shared_ptr<const NativeDrawReplayTextureVersion>& version) noexcept;
    void           UseStored(Recording& recording, const NativeDrawReplayTextureVersion* key, StoredTexture& entry);
    void           ReturnStored(StoredTexture& entry) noexcept;
    void           EvictStored(StoredTextures::iterator found) noexcept;
    void           SweepStore() noexcept;
    // The open list was submitted with value, or may have run and cannot be proven (the lost value).
    void PublishStore(Recording& recording, std::uint64_t value) noexcept;
    // The open list will never run: what it uploaded is dropped, what it only sampled stays.
    void DiscardStore(Recording& recording) noexcept;
    bool UploadTexture(const NativeDrawReplayTexture& texture, const NativeDrawReplayTextureBinding* binding, Recording& recording, plume::RenderTexture*& out, NativeTextureDesc& outDesc, std::string& error);
    // Allocates upload ranges in the open batch; with no room the batch is split or older batches are
    // waited for first. Callers re-read payload bytes after it, since a completion run during the
    // wait can change what shared payloads alias.
    bool AllocateUploads(Recording& recording, const std::uint64_t* sizes, const std::uint32_t* alignments, NativeUploadRef* out, std::size_t count, std::string& error);
    bool MakeRoom(Recording& recording, std::string& error);

    // Takes the next slot once its frame retired and its lease is reusable (an unclaimed offer is
    // dropped; a consumer-owned one is waited for up to waitTimeout). A publisher that throws during
    // the retirement this call performs is not rechecked, so its slot can still be returned.
    bool AcquireOutputSlot(OutputSlot*& slot, std::string& error);
    bool PublishOutput(OutputSlot& slot, std::uint64_t value, std::uint64_t& token, std::string& error);

    bool RecordOutput(const NativeRenderFrame& frame, Recording& recording, std::string& error);
    bool EnsureHelpers(std::string& error);
    bool ImportFrameTextures(const NativeRenderFrame& frame, Recording& recording, std::string& error);
    // The owner of the texture an import names, by the raw executor's policy.
    Shared ResolveImport(const NativeRenderFrameTexture& texture, std::string& error);
    // Before the final submission: the textures this frame leaves under their keys.
    void PrepareRetention(Recording& recording);
    void ReplaceRetained(Pending& entry) noexcept;
    // Gives a texture back to the pool under value when nothing else holds it. The pool may refuse it;
    // the caller then keeps what comes back alive until value.
    std::optional<HeldTexture> ReleaseShared(Shared& owner, std::uint64_t value) noexcept;
    // The same under the newest submitted value, outside any frame's submission.
    void ReleaseLate(Shared& owner) noexcept;
    // Moves what the recording holds that a queued list may use into entry.held and entry.buffers. If a
    // reservation fails the GPU-owned objects are leaked, never freed under a queued list.
    void HandOver(Recording& recording, Pending& entry) noexcept;
    void RestoreChain(Recording& recording);
    // Keeps attachment sets for later passes by entry count, not bytes; above the limit parked sets are
    // dropped and resume is disabled.
    void PrepareAttachmentCache(const NativeRenderFrame& frame, Recording& recording);
    void PrepareChain(Recording& recording);
    // Names a surface key under which the frame would adopt a texture the chain adopted under another key, or null.
    const char* ChainSurfaceRefusal(const NativeRenderFrame& frame) const;
    void        KeepChain(Recording& recording) noexcept;
    // Drops the chain; its textures wait for the newest queued list.
    void AbandonChain() noexcept;
    // Releases every texture an owner holds so that Shutdown leaves them.
    static void LeakShared(Shared& owner) noexcept;
    bool        RecordResolve(const NativeRenderFrameResolve& resolve, Recording& recording, std::string& error);
    // Copies a whole texture, at its own format, into a readback buffer of the open batch.
    bool                                 RecordTextureCopyOut(std::uint64_t textureId, Recording& recording, RawOutputBuffer& out, std::string& error);
    bool                                 RecordResolveReadback(const NativeRenderFrameResolve& resolve, Recording& recording, std::string& error);
    bool                                 RecordRawOutput(const NativeRenderFrame& frame, Recording& recording, std::string& error);
    std::unique_ptr<plume::RenderBuffer> TakeReadbackBuffer(std::uint64_t bytes, std::string& error);
    // Returned buffers wait for the next submission to complete before reuse.
    void ReclaimReadbacks() noexcept;
    // One presented frame's tick of every idle pool: reclaim what completed, then destroy what aged out.
    void EndPoolFrame() noexcept;
    bool ReadRawOutput(Pending& entry, NativePlumeFrameOutcome& outcome, std::string& error);
    bool RecordSurfaceAssembly(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, Recording& recording, std::string& error);
    bool RecordSurfaceConversion(const NativeRenderFrameSurface& surface, const NativeRenderFrameTexture& tile, Recording& recording, std::string& error);
    // Overwrites every texel of a texture in copy-destination layout with zeros, in bands of the upload ring.
    bool ZeroFill(plume::RenderTexture* texture, const NativeTextureDesc& desc, Recording& recording, std::string& error);
    bool SingleTarget(plume::RenderTexture* texture, Recording& recording, std::uint32_t& id, std::string& error);
    // The staged texture of key (which the frame may write in place) or else the stored one, if it has
    // this shape and usage; null when neither has.
    plume::RenderTexture* FindSurface(const Recording& recording, std::uint64_t key, const NativeTextureDesc& shape, bool& staged) const;
    // Copies all of src into dst, which keeps its layout.
    bool CopyWhole(plume::RenderTexture* dst, plume::RenderTexture* src, Recording& recording, std::string& error);
    void StageSurface(Recording& recording, std::uint64_t key, Shared owner);
    bool StageAdoptedSurfaces(const NativeRenderFrame& frame, Recording& recording, std::string& error);
    // Before the final submission: makes room in the store for the staged keys.
    void PrepareSurfaceCommit(Recording& recording);
    // After the final submission: staged textures replace their keys' and released keys leave. A later
    // readback or publication failure does not roll this back; cannot throw.
    void CommitSurfaces(Recording& recording, Pending& pending, std::uint64_t value) noexcept;
    // After a submission that did not happen or whose outcome is unknown.
    void AbortSurfaceCommit(Recording& recording) noexcept;
    // Counts commands into the open batch, submitting it first when they would pass the bound.
    bool       ReserveCommands(Recording& recording, std::size_t commands, std::string& error);
    bool       OpenBatch(Recording& recording, std::string& error);
    bool       SplitBatch(Recording& recording, std::string& error);
    Submission SubmitBatch(Recording& recording, bool final, NativePlumeFrameCompletion completion, std::string& error);
    // Drops an unsubmitted recording: ends its list, resets its layouts and destroys its textures instead
    // of pooling them, since their tracked layouts came from barriers the GPU never ran.
    void Discard(Recording& recording) noexcept;
    // Marks the device lost when the device, the timeline or the resources say so, and runs the
    // pending completions with a failure.
    bool Observe();
    void Lose(const char* why);
    void Complete(Pending& entry, bool success, std::string error);

    struct ResidentChunk
    {
        std::unique_ptr<plume::RenderBuffer> buffer;
        std::uint8_t*                        mapped = nullptr;
    };

    void InitResidency();
    void InitIndexResidency();
    // Unmaps and destroys the chunks, or leaks them when the GPU may still read them.
    void ReleaseResidency(bool idle) noexcept;
    void ReleaseIndexResidency(bool idle) noexcept;
    void PublishResidency() noexcept;
    // A recording packet ended: what it left resident stays when it succeeded, and nothing does when it failed.
    void EndResidencyPacket(bool success, bool swap) noexcept;

    // Mark charges the time since the last mark to a phase, weighted by the sampling interval; AddExact
    // charges a span timed on every draw. A scope moves the mark past itself so its time is not charged twice.
    void          RememberPipeline(const std::string& memo, const NativeDrawReplayRecipe& recipe, std::uint32_t id);
    void          DropPipelineMemo() noexcept;
    std::uint64_t Mark(NativePlumePhase phase) noexcept;
    void          AddExact(NativePlumePhase phase, std::uint64_t nanoseconds) noexcept;
    void          StartMarks() noexcept;

    void StopMarks() noexcept
    {
        clocked_ = false;
    }

    void ChargeStage(std::chrono::steady_clock::time_point now) noexcept;
    // Blocks on the timeline for the oldest batch, and counts the time as a wait.
    std::uint64_t WaitTimeline(std::uint64_t value, std::chrono::steady_clock::time_point deadline);

    bool                                  timing_ = false;
    NativePlumeStage                      stage_  = NativePlumeStage::Other;
    std::chrono::steady_clock::time_point stageSince_{}, markAt_{};
    bool                                  clocked_    = false;
    std::uint32_t                         clockDepth_ = 0, sampleSeen_ = 0, samplePick_ = 0;
    std::uint64_t                         sampleState_ = 0;
    std::chrono::steady_clock::time_point clockScopeStart_{};

    plume::RenderDevice&                       device_;
    Options                                    options_;
    NativePlumeDrawLimits                      limits_;
    NativePlumeQueuePtr                        queue_;
    std::unique_ptr<NativePlumeTimeline>       timeline_;
    std::unique_ptr<NativePlumeFrameResources> resources_;

    // Pipelines by shader payload identity and state. An entry holds its payloads, so an address cannot
    // be reused for other bytes while it is listed. Dropped whole at kPipelineMemoBound and at Shutdown.
    struct PipelineMemoEntry
    {
        std::shared_ptr<const std::vector<std::uint8_t>> vertex, pixel;
        std::uint32_t                                    id = 0;
    };

    static constexpr std::size_t                           kPipelineMemoBound = 4096;
    std::unordered_map<std::string, PipelineMemoEntry>     pipelineMemo_;
    std::vector<std::unique_ptr<NativePlumeFrameRecorder>> freeRecorders_;
    std::deque<Pending>                                    inFlight_;
    // The surface store, by surface key. A null entry holds the place of a key a frame is about to store.
    std::unordered_map<std::uint64_t, Shared> surfaces_;
    // The textures the latest completed terminal frame retained, by persistent key. A successful
    // terminal frame replaces the set; a later frame imports a key from the surface store first, then here.
    std::unordered_map<std::uint64_t, Shared>          retained_;
    StoredTextures                                     versionTextures_;
    std::uint64_t                                      versionTextureBytes_ = 0, recordingSerial_ = 0;
    std::unique_ptr<vertex_residency::VertexResidency> residency_;
    std::vector<ResidentChunk>                         residentChunks_;
    std::uint64_t                                      residencyGeneration_ = 0;
    std::unique_ptr<vertex_residency::IndexResidency>  indexResidency_;
    std::vector<ResidentChunk>                         indexChunks_;
    std::uint64_t                                      indexResidencyGeneration_ = 0;
    // Set when the index table could not be created: its draws count as a fallback.
    bool                                            indexInitFailed_ = false;
    std::unique_ptr<Chain>                          chain_;
    std::array<OutputSlot, kNativePlumeOutputSlots> outputs_;
    std::size_t                                     nextOutput_ = 0;
    NativeTitleOutputPublisher                      publisher_;
    bool                                            inCallback_ = false;
    std::unique_ptr<NativePlumeHelpers>             helpers_;
    const char*                                     helpersRefusal_ = nullptr;
    bool                                            helpersTried_   = false;
    NativePlumeCallCounts*                          counts_         = nullptr;
    NativePlumeExecutorStats                        stats_;
    std::shared_ptr<NativePipelinePrecache>         precache_;
    std::unique_ptr<NativePipelineBuildLog>         pipelineLog_;
    // Readback buffers idle or waiting for a value, and those their last holders posted from any thread;
    // the hub is shared with the handles.
    std::shared_ptr<NativePlumeReadbackHub> readbacks_;
    bool                                    lost_     = false;
    bool                                    shutDown_ = false;
    // Set once the objects are released or leaked; the calls that use them stop.
    bool released_ = false;
    bool leaked_   = false;
};

} // namespace rerevved::gpu
