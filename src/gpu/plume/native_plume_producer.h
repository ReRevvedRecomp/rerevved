#pragma once

#include "gpu/d3d12/native_draw_replay.h"
#include "gpu/d3d12/native_gpu_timeline.h"
#include "gpu/d3d12/native_render_frame.h"
#include "gpu/plume/native_plume_admission.h"
#include "gpu/plume/native_plume_executor.h"
#include "gpu/plume/native_plume_release_queue.h"
#include "gpu/present/native_output_lease.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>

namespace rerevved::gpu
{

// Moves the output bytes into the result; the caller reads nothing from the outcome afterwards.
inline void MoveOutcomeOutput(NativePlumeFrameOutcome& outcome, NativeDrawReplayResult& result) noexcept
{
    result.rawOutput      = std::move(outcome.rawOutput);
    result.resolvedOutput = std::move(outcome.resolvedOutput);
    result.rawRowPitch    = outcome.rawRowPitch;
}

// The values are passed in because their storage lives in the app.
void NativePlumeApplyStreamCvars(bool streamQueue, bool directStream, std::uint32_t directHeldTerminals);

inline constexpr const char* kNativePlumeProducerUnavailable = "native Plume draw stream is unavailable";
inline constexpr const char* kNativePlumeProducerStopped     = "native draw stream stopped before terminal submission";
inline constexpr const char* kNativePlumeProducerFailed      = "native Plume draw stream stopped after a failed frame";
inline constexpr const char* kNativePlumeProducerUncounted   = "native render frame retained input capacities could not be counted";

// An input-size check on one request's own retained input capacities, not on what other requests hold.
inline constexpr const char*   kNativePlumeProducerTooLarge = "native render frame retained input capacities exceed the owned byte bound";
inline constexpr std::uint64_t kNativePlumeRequestBytes     = std::uint64_t(512) << 20;

inline constexpr std::uint64_t kNativePlumeFrameBytesUnknown = UINT64_MAX;

std::uint64_t NativePlumeFrameBytes(const NativeRenderFrame& frame);

std::string NativePlumeStreamOptionsStatement();

// Guest threads poll the stream's timeline after the executor that owns the real one is gone. Detach waits for
// callers in flight, each held at most one wait slice, so the inner timeline is never touched afterwards.
class NativePlumeForwardingTimeline final : public NativeGpuTimeline
{
public:
    static constexpr std::chrono::milliseconds kSlice{ 10 };

    explicit NativePlumeForwardingTimeline(const NativeGpuTimeline* inner) noexcept;

    std::uint64_t Completed() const override;
    std::uint64_t Wait(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const override;

    // value is what Completed reports from then on: a value the GPU reached, or kNativeGpuTimelineLost.
    void Detach(std::uint64_t value) noexcept;
    void MarkLost() noexcept;

private:
    mutable std::shared_mutex mutex_;
    const NativeGpuTimeline*  inner_;
    std::uint64_t             final_ = 0;
};

// The timeline must outlive Stop, and Stop must run before the timeline detaches. The hook runs on the wake
// thread and must be cheap; one call may cover several completed lists, and one more reports lost.
class NativePlumeCompletionWake final
{
public:
    NativePlumeCompletionWake(const NativeGpuTimeline& timeline, std::function<void()> notify);
    ~NativePlumeCompletionWake();

    NativePlumeCompletionWake(const NativePlumeCompletionWake&)            = delete;
    NativePlumeCompletionWake& operator=(const NativePlumeCompletionWake&) = delete;

    void Stop() noexcept;

private:
    void Run();

    const NativeGpuTimeline& timeline_;
    std::function<void()>    notify_;
    std::mutex               mutex_;
    std::condition_variable  stopped_;
    bool                     stop_ = false;
    std::thread              thread_;
};

struct NativePlumeProducerOptions
{
    NativePlumeExecutorOptions executor;
    // Requests the stream holds at once, the one it records included.
    std::size_t queueDepth = 2;
    // Terminal frames held at once, 1 to 4; prefix packets never wait for a slot. 0 holds queueDepth requests
    // of either kind.
    std::size_t heldTerminals = 0;
    // Recorded frames are destroyed on a release thread, or on the stream thread if the queue refuses them;
    // refused or canceled frames and the prefix chain stay with the stream thread.
    bool offthreadRelease = false;
    bool validateMemo     = false;
    // With offthreadRelease, a recorded request's slot is released at hand-over; its bytes stay charged until
    // the frame is destroyed.
    bool                     handoffSlotRelease   = false;
    bool                     admissionDiagnostics = false;
    std::chrono::nanoseconds admissionEventThreshold{ std::chrono::milliseconds(10) };
    std::function<void()>    beforeHandoff;
    bool                     pipelinePrecache = false;
};

enum class NativePlumeStreamState : std::uint8_t
{
    Other,
    Retire,
    Idle,
    IdleGpu,
    Record,
    Release,
};

const char* NativePlumeStreamStateName(NativePlumeStreamState state) noexcept;

// Charges are queued, on the stream thread (popped, not yet released or confirmed handed) or handed: the
// hand-over succeeded and the release thread has not released the charge.
struct NativePlumeAdmissionSnapshot
{
    NativePlumeStreamState stream        = NativePlumeStreamState::Other;
    bool                   releaseThread = false;
    std::size_t            releaseQueued = 0, releaseDestroying = 0;
    std::uint64_t          releaseDestroyed      = 0;
    std::uint64_t          releaseCpuNanoseconds = 0;
    bool                   releaseCpuKnown       = false;
    std::size_t            requests = 0, terminals = 0;
    std::uint64_t          bytes           = 0;
    std::size_t            queuedTerminals = 0, queuedPackets = 0, streamTerminals = 0, streamPackets = 0, handedTerminals = 0, handedPackets = 0;
};

std::string FormatNativePlumeAdmissionWait(std::uint64_t nanoseconds, NativePlumeAdmissionStats::Cause cause, bool prefix, const NativePlumeAdmissionSnapshot& start, const NativePlumeAdmissionSnapshot& end);

struct NativePlumeProducerCounts
{
    std::uint64_t framesRetired = 0;
};

// One stream thread owns a NativePlumeExecutor and runs requests in queue order. A terminal's future settles at
// retirement, after a GPU output was offered to the publisher; a prefix packet's at submission with its list's value.
// Start and Shutdown must run on the session thread, which creates queues on the shared device.
class NativePlumeProducer final
{
public:
    using Options = NativePlumeProducerOptions;

    // The Set* defaults are written once at startup, before a producer is made.
    static void        SetDefaultQueueDepth(std::size_t depth) noexcept;
    static std::size_t DefaultQueueDepth() noexcept;
    static void        SetDefaultHeldTerminals(std::size_t count) noexcept;
    static std::size_t DefaultHeldTerminals() noexcept;
    static void        SetDefaultVertexResidency(bool enabled, bool exact) noexcept;
    static bool        DefaultVertexResidency() noexcept;
    static bool        DefaultVertexResidencyExact() noexcept;
    static void        SetDefaultIndexResidency(bool enabled) noexcept;
    static bool        DefaultIndexResidency() noexcept;
    static void        SetDefaultRecorderCost(bool offthreadRelease, bool sharedCubeSet, bool validateMemo) noexcept;
    static bool        DefaultValidateMemo() noexcept;
    static bool        DefaultOffthreadRelease() noexcept;
    static bool        DefaultSharedCubeSet() noexcept;
    static void        SetDefaultAdmissionOptions(bool diagnostics, bool handoffSlotRelease) noexcept;
    static bool        DefaultAdmissionDiagnostics() noexcept;
    static bool        DefaultHandoffSlotRelease() noexcept;
    static void        SetDefaultFramebufferDedupe(bool enabled) noexcept;
    static bool        DefaultFramebufferDedupe() noexcept;
    static void        SetDefaultViewCache(bool enabled) noexcept;
    static bool        DefaultViewCache() noexcept;
    // With record, the executor's pipelineLog is also set, so the recording holds the builds from the first frame.
    static void    SetDefaultPipelinePrecache(bool enabled, bool record) noexcept;
    static bool    DefaultPipelinePrecache() noexcept;
    static Options DefaultOptions();

    explicit NativePlumeProducer(const Options& options = {});
    ~NativePlumeProducer();

    NativePlumeProducer(const NativePlumeProducer&)            = delete;
    NativePlumeProducer& operator=(const NativePlumeProducer&) = delete;

    bool Start(std::string& error, plume::RenderDevice* device, NativeTitleOutputPublisher publisher);

    // Valid past Shutdown; null before a successful Start.
    std::shared_ptr<NativeGpuTimeline> AcquireStreamTimeline() const;

    // A terminal frame that continues a prefix sets continuedPrefixPasses. Blocks for admission; on false,
    // completion is unset and error says why.
    bool                   QueueFrame(NativeRenderFrame frame, std::shared_future<NativeDrawReplayResult>& completion, std::string& error);
    bool                   QueuePasses(NativeRenderFrame passes, std::shared_future<NativeDrawReplayResult>& recording, std::string& error);
    NativeDrawReplayResult SubmitFrame(NativeRenderFrame frame);

    void RequestStop();
    // False when the executor could not prove the GPU idle and leaked its objects; the owner must then retain
    // the presentation host and its device. Idempotent.
    bool Shutdown();

    // Runs after each settled request and each time the GPU finishes a list, one call at a time, on the stream, wake,
    // shutdown or cancelling thread; it must be cheap and must not re-enter the producer. Replacing it waits for a call in progress.
    void SetCompletionNotify(std::function<void()> notify);

    bool CastableGuestWordTextures() const noexcept
    {
        return castable_.load(std::memory_order_relaxed);
    }

    NativePlumeProducerCounts   Counts() const noexcept;
    NativePlumeAdmissionStats   AdmissionStats() const noexcept;
    std::uint64_t               AdmittedBytes() const;
    std::size_t                 AdmissionWaiters() const;
    NativePlumeSlotReleaseStats SlotReleaseStats() const;

    bool AdmissionDiagnostics() const noexcept
    {
        return options_.admissionDiagnostics;
    }

    std::string                  LastAdmissionWaitEvent() const;
    NativePlumeAdmissionSnapshot AdmissionSnapshot() const;

    NativePlumeStreamState StreamState() const noexcept
    {
        return streamState_.load(std::memory_order_relaxed);
    }

    // The stream samples this at the start of each loop iteration.
    void SetTiming(bool enabled) noexcept
    {
        timing_.store(enabled, std::memory_order_relaxed);
    }

    // The stream thread attaches it before a later request. False when pipelinePrecache is off or the producer is stopping.
    bool AttachPipelinePrecache(std::shared_ptr<NativePipelinePrecache> precache);

    NativePlumeExecutorStats ExecutorStats() const;

    std::uint32_t StreamThreadId() const noexcept
    {
        return streamThreadId_.load(std::memory_order_relaxed);
    }

    bool Failed() const noexcept
    {
        return failedFlag_.load(std::memory_order_acquire);
    }

private:
    struct Settlement
    {
        std::promise<NativeDrawReplayResult> promise;
        std::atomic<bool>                    done{ false };
    };

    struct Request
    {
        NativeRenderFrame           frame;
        std::shared_ptr<Settlement> settlement;
        bool                        prefix = false;
        std::uint64_t               bytes  = 0;
    };

    bool Enqueue(NativeRenderFrame frame, bool prefix, std::shared_future<NativeDrawReplayResult>& future, std::string& error);
    void Run();
    bool Execute(Request& request);
    // breaksStream ends the stream.
    void                         Reject(const std::shared_ptr<Settlement>& settlement, std::string error, bool breaksStream, std::uint64_t submittedFence);
    void                         Settle(const std::shared_ptr<Settlement>& settlement, NativeDrawReplayResult result);
    void                         SettleOutcome(const std::shared_ptr<Settlement>& settlement, NativePlumeFrameOutcome& outcome);
    void                         PrefixRetired(const NativePlumeFrameOutcome& outcome);
    void                         FailLocked(const char* text);
    void                         CancelQueuedLocked(const char* text);
    void                         Notify() noexcept;
    void                         PublishCounts() noexcept;
    NativePlumeAdmissionSnapshot SnapshotLocked() const noexcept;

    void SetStreamState(NativePlumeStreamState state) noexcept
    {
        if (options_.admissionDiagnostics)
            streamState_.store(state, std::memory_order_relaxed);
    }

    void FinishRequest(Request& request, bool recorded, std::unique_lock<std::mutex>& lock);
    // Stream thread only: starts a new validation chain and destroys the old state on this thread.
    void ResetChain();

    Options options_;

    mutable std::mutex                  mutex_;
    std::condition_variable             cv_;
    std::deque<Request>                 queue_;
    bool                                running_  = false;
    bool                                stopping_ = false;
    bool                                failed_   = false;
    NativePlumeAdmission                admission_;
    bool                                queuedChainOpen_ = false;
    std::array<std::size_t, 2>          streamHolds_{}, handedHolds_{};
    NativePlumeSlotReleaseStats         slotRelease_;
    std::string                         lastEvent_;
    std::atomic<NativePlumeStreamState> streamState_{ NativePlumeStreamState::Other };

    // Stream thread only: the open chain's validation state.
    NativeRenderFramePrefixState chain_;
    bool                         chainOpen_ = false;

    std::unique_ptr<NativePlumeExecutor>           executor_;
    std::shared_ptr<NativePlumeForwardingTimeline> timeline_;
    std::unique_ptr<NativePlumeCompletionWake>     wake_;
    // Set by the wake thread when the timeline advances and by AttachPipelinePrecache; the stream thread clears it.
    bool retireHint_ = false;
    // Under mutex_. The stream takes it where it clears retireHint_ and before each request, so no frame
    // records ahead of an earlier attach.
    std::shared_ptr<NativePipelinePrecache> pendingPrecache_;
    std::thread                             thread_;
    // Started before thread_, stopped after it ends.
    NativePlumeReleaseQueue release_;
    std::mutex              notifyMutex_;
    std::function<void()>   notify_;
    std::atomic<bool>       castable_{ false };
    std::atomic<bool>       failedFlag_{ false };
    // The stream thread ended: later executor callbacks run on the shutdown thread and are closed.
    std::atomic<bool>          afterStream_{ false };
    bool                       streamIdle_ = false;
    std::atomic<bool>          timing_{ false };
    std::atomic<std::uint32_t> streamThreadId_{ 0 };
    mutable std::mutex         statsMutex_;
    NativePlumeExecutorStats   published_;
    std::atomic<std::uint64_t> framesRetired_{ 0 };

    std::mutex shutdownMutex_;
    bool       shutDown_            = false;
    bool       clean_               = true;
    void*      releaseThreadHandle_ = nullptr;
};

} // namespace rerevved::gpu
