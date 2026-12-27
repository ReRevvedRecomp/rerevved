#include "gpu/plume/native_plume_producer.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/d3d12/native_resource_pool.h"
#include "gpu/plume/native_plume_executor_internal.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <algorithm>
#include <exception>
#include <format>
#include <new>
#include <optional>
#include <utility>

REXCVAR_DECLARE(bool, native_vertex_residency);
REXCVAR_DECLARE(bool, native_vertex_residency_exact);
REXCVAR_DECLARE(bool, native_index_residency);

namespace rerevved::gpu
{

namespace
{

// Bounds a look at the timeline that the completion wake missed.
constexpr std::chrono::milliseconds kRetireSlice{ 1 };

std::atomic<std::size_t> defaultQueueDepth{ 2 };
std::atomic<std::size_t> defaultHeldTerminals{ 0 };
std::atomic<bool>        defaultVertexResidency{ true };
std::atomic<bool>        defaultVertexResidencyExact{ false };
std::atomic<bool>        defaultIndexResidency{ true };
std::atomic<bool>        defaultOffthreadRelease{ false };
std::atomic<bool>        defaultSharedCubeSet{ false };
std::atomic<bool>        defaultValidateMemo{ false };
std::atomic<bool>        defaultFramebufferDedupe{ false };
std::atomic<bool>        defaultViewCache{ false };
std::atomic<bool>        defaultPipelinePrecache{ false };
std::atomic<bool>        defaultPipelineLog{ false };
std::atomic<bool>        defaultAdmissionDiagnostics{ false };
std::atomic<bool>        defaultHandoffSlotRelease{ false };

std::uint64_t NanosecondsSince(std::chrono::steady_clock::time_point since) noexcept
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count());
}

std::string FormatSnapshot(const char* at, const NativePlumeAdmissionSnapshot& state)
{
    const std::string cpu = state.releaseCpuKnown ? std::format("{:.1f}", double(state.releaseCpuNanoseconds) / 1e6) : std::string("na");
    return std::format(" {0}_stream={1} {0}_release_thread={2} {0}_release_queued={3} {0}_release_destroying={4} {0}_release_destroyed={5} {0}_release_cpu_ms={15}"
                       " {0}_requests={6} {0}_terminals={7} {0}_bytes={8} {0}_queued_terminals={9} {0}_queued_packets={10}"
                       " {0}_stream_terminals={11} {0}_stream_packets={12} {0}_handed_terminals={13} {0}_handed_packets={14}",
                       at,
                       NativePlumeStreamStateName(state.stream),
                       state.releaseThread ? "on" : "off",
                       state.releaseQueued,
                       state.releaseDestroying,
                       state.releaseDestroyed,
                       state.requests,
                       state.terminals,
                       state.bytes,
                       state.queuedTerminals,
                       state.queuedPackets,
                       state.streamTerminals,
                       state.streamPackets,
                       state.handedTerminals,
                       state.handedPackets,
                       cpu);
}

std::uint64_t FrameBytes(const NativeRenderFrame& frame, detail::OwnerSet& owners)
{
    try
    {
        owners.clear();
        detail::OwnedCollector collector{ owners };
        detail::VisitNativeRenderFrameOwnedBytes(frame, collector.Visitor());
        return collector.bytes;
    }
    catch (const std::bad_alloc&)
    {
        owners.clear();
        return kNativePlumeFrameBytesUnknown;
    }
}

// Past this the set is rebuilt instead of kept, so one huge frame does not pin its buckets.
constexpr std::size_t kKeptOwnerBuckets = 1U << 16;

} // namespace

std::uint64_t NativePlumeFrameBytes(const NativeRenderFrame& frame)
try
{
    // One set per calling thread, so callers share nothing and need no lock. It is kept across calls
    // because a fresh set's bucket allocation may fail.
    thread_local std::unique_ptr<detail::OwnerSet> owners;
    if (!owners)
        owners = std::make_unique<detail::OwnerSet>();
    const auto bytes = FrameBytes(frame, *owners);
    if (owners->bucket_count() > kKeptOwnerBuckets)
        owners.reset();
    return bytes;
}
catch (const std::bad_alloc&)
{
    return kNativePlumeFrameBytesUnknown;
}

const char* NativePlumeStreamStateName(NativePlumeStreamState state) noexcept
{
    switch (state)
    {
        case NativePlumeStreamState::Retire:
            return "retire";
        case NativePlumeStreamState::Idle:
            return "idle";
        case NativePlumeStreamState::IdleGpu:
            return "idle_gpu";
        case NativePlumeStreamState::Record:
            return "record";
        case NativePlumeStreamState::Release:
            return "release";
        case NativePlumeStreamState::Other:
            break;
    }
    return "other";
}

std::string FormatNativePlumeAdmissionWait(std::uint64_t nanoseconds, NativePlumeAdmissionStats::Cause cause, bool prefix, const NativePlumeAdmissionSnapshot& start, const NativePlumeAdmissionSnapshot& end)
{
    return std::format("ms={:.1f} cause={} request={}", double(nanoseconds) / 1e6, cause == NativePlumeAdmissionStats::Slot ? "slot" : "bytes", prefix ? "packet" : "terminal") +
           FormatSnapshot("start", start) + FormatSnapshot("end", end);
}

std::string NativePlumeStreamOptionsStatement()
{
    return "native_executor=plume runs its own bounded stream, so these raw stream options have no effect: native_frame_command_owners. native_stream_queue sets its queue depth (2, or 1 when false); native_direct_stream and native_direct_held_terminals set its admission as they do for raw (terminal frames held, prefix packets never wait; with native_direct_stream or native_stream_queue false: queue depth requests); native_vertex_residency and native_vertex_residency_exact apply to its resident vertex buffers, and native_index_residency to its resident index buffers, as they do to raw.";
}

NativePlumeForwardingTimeline::NativePlumeForwardingTimeline(const NativeGpuTimeline* inner) noexcept
: inner_(inner)
{
}

std::uint64_t NativePlumeForwardingTimeline::Completed() const
{
    std::shared_lock lock(mutex_);
    return inner_ ? inner_->Completed() : final_;
}

std::uint64_t NativePlumeForwardingTimeline::Wait(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const
{
    for (;;)
    {
        std::uint64_t completed;
        {
            std::shared_lock lock(mutex_);
            if (!inner_)
                return final_;
            completed = inner_->Wait(value, std::min(deadline, std::chrono::steady_clock::now() + kSlice));
        }
        if (completed >= value || completed == kNativeGpuTimelineLost || std::chrono::steady_clock::now() >= deadline)
            return completed;
    }
}

void NativePlumeForwardingTimeline::Detach(std::uint64_t value) noexcept
{
    std::unique_lock lock(mutex_);
    inner_ = nullptr;
    final_ = value;
}

void NativePlumeForwardingTimeline::MarkLost() noexcept
{
    Detach(kNativeGpuTimelineLost);
}

void NativePlumeApplyStreamCvars(bool streamQueue, bool directStream, std::uint32_t directHeldTerminals)
{
    NativePlumeProducer::SetDefaultQueueDepth(streamQueue ? NativeRendererD3D12::kDrawStreamQueueDepth : 1);
    const auto held = std::clamp<std::uint32_t>(directHeldTerminals, 1, 4);
    NativePlumeProducer::SetDefaultHeldTerminals(directStream && streamQueue ? held : 0);
    NativePlumeProducer::SetDefaultVertexResidency(REXCVAR_GET(native_vertex_residency), REXCVAR_GET(native_vertex_residency_exact));
    NativePlumeProducer::SetDefaultIndexResidency(REXCVAR_GET(native_index_residency));
}

NativePlumeCompletionWake::NativePlumeCompletionWake(const NativeGpuTimeline& timeline, std::function<void()> notify)
: timeline_(timeline)
, notify_(std::move(notify))
, thread_(&NativePlumeCompletionWake::Run, this)
{
}

NativePlumeCompletionWake::~NativePlumeCompletionWake()
{
    Stop();
}

void NativePlumeCompletionWake::Stop() noexcept
{
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    stopped_.notify_all();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
        thread_.join();
}

void NativePlumeCompletionWake::Run()
{
#if defined(_WIN32)
    SetThreadDescription(GetCurrentThread(), L"NativePlumeWake");
#endif
    const auto stopping = [this]
    {
        std::lock_guard lock(mutex_);
        return stop_;
    };
    // From zero, not from the value at thread start: a list that finished before this thread first looked is announced too.
    std::uint64_t seen = 0;
    while (!stopping())
    {
        const auto deadline = std::chrono::steady_clock::now() + NativePlumeForwardingTimeline::kSlice;
        const auto done     = timeline_.Wait(seen + 1, deadline);
        if (done == kNativeGpuTimelineLost)
        {
            if (notify_)
                notify_();
            return;
        }
        if (done > seen)
        {
            seen = done;
            if (notify_)
                notify_();
            continue;
        }
        // A wait that ended before its deadline without progress must not spin.
        std::unique_lock lock(mutex_);
        stopped_.wait_until(lock, deadline, [this]
                            {
                                return stop_;
                            });
    }
}

void NativePlumeProducer::SetDefaultQueueDepth(std::size_t depth) noexcept
{
    defaultQueueDepth.store(std::max<std::size_t>(depth, 1), std::memory_order_relaxed);
}

std::size_t NativePlumeProducer::DefaultQueueDepth() noexcept
{
    return defaultQueueDepth.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultHeldTerminals(std::size_t count) noexcept
{
    defaultHeldTerminals.store(count, std::memory_order_relaxed);
}

std::size_t NativePlumeProducer::DefaultHeldTerminals() noexcept
{
    return defaultHeldTerminals.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultVertexResidency(bool enabled, bool exact) noexcept
{
    defaultVertexResidency.store(enabled, std::memory_order_relaxed);
    defaultVertexResidencyExact.store(exact, std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultVertexResidency() noexcept
{
    return defaultVertexResidency.load(std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultVertexResidencyExact() noexcept
{
    return defaultVertexResidencyExact.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultIndexResidency(bool enabled) noexcept
{
    defaultIndexResidency.store(enabled, std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultIndexResidency() noexcept
{
    return defaultIndexResidency.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultRecorderCost(bool offthreadRelease, bool sharedCubeSet, bool validateMemo) noexcept
{
    defaultValidateMemo.store(validateMemo, std::memory_order_relaxed);
    defaultOffthreadRelease.store(offthreadRelease, std::memory_order_relaxed);
    defaultSharedCubeSet.store(sharedCubeSet, std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultOffthreadRelease() noexcept
{
    return defaultOffthreadRelease.load(std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultValidateMemo() noexcept
{
    return defaultValidateMemo.load(std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultSharedCubeSet() noexcept
{
    return defaultSharedCubeSet.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultAdmissionOptions(bool diagnostics, bool handoffSlotRelease) noexcept
{
    defaultAdmissionDiagnostics.store(diagnostics, std::memory_order_relaxed);
    defaultHandoffSlotRelease.store(handoffSlotRelease, std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultAdmissionDiagnostics() noexcept
{
    return defaultAdmissionDiagnostics.load(std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultHandoffSlotRelease() noexcept
{
    return defaultHandoffSlotRelease.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultFramebufferDedupe(bool enabled) noexcept
{
    defaultFramebufferDedupe.store(enabled, std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultFramebufferDedupe() noexcept
{
    return defaultFramebufferDedupe.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultViewCache(bool enabled) noexcept
{
    defaultViewCache.store(enabled, std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultViewCache() noexcept
{
    return defaultViewCache.load(std::memory_order_relaxed);
}

void NativePlumeProducer::SetDefaultPipelinePrecache(bool enabled, bool record) noexcept
{
    defaultPipelinePrecache.store(enabled || record, std::memory_order_relaxed);
    defaultPipelineLog.store(record, std::memory_order_relaxed);
}

bool NativePlumeProducer::DefaultPipelinePrecache() noexcept
{
    return defaultPipelinePrecache.load(std::memory_order_relaxed);
}

NativePlumeProducer::Options NativePlumeProducer::DefaultOptions()
{
    Options options;
    options.queueDepth                       = DefaultQueueDepth();
    options.heldTerminals                    = DefaultHeldTerminals();
    options.executor.vertexResidency         = DefaultVertexResidency();
    options.executor.vertexResidencyExact    = DefaultVertexResidencyExact();
    options.executor.indexResidency          = DefaultIndexResidency();
    options.executor.resources.sharedCubeSet = DefaultSharedCubeSet();
    options.executor.framebufferDedupe       = DefaultFramebufferDedupe();
    options.executor.resources.viewCache     = DefaultViewCache();
    options.offthreadRelease                 = DefaultOffthreadRelease();
    options.validateMemo                     = DefaultValidateMemo();
    options.admissionDiagnostics             = DefaultAdmissionDiagnostics();
    options.handoffSlotRelease               = DefaultHandoffSlotRelease();
    options.pipelinePrecache                 = DefaultPipelinePrecache();
    options.executor.pipelineLog             = defaultPipelineLog.load(std::memory_order_relaxed);
    return options;
}

NativePlumeProducer::NativePlumeProducer(const Options& options)
: options_(options)
, admission_(NativePlumeAdmissionLimits{ options_.queueDepth, options_.heldTerminals })
{
}

NativePlumeProducer::~NativePlumeProducer()
{
    Shutdown();
#if defined(_WIN32)
    if (releaseThreadHandle_)
        CloseHandle(releaseThreadHandle_);
#endif
}

bool NativePlumeProducer::Start(std::string& error, plume::RenderDevice* device, NativeTitleOutputPublisher publisher)
{
    error.clear();
    if (!device)
    {
        error = "native_executor=plume needs the host's Plume device";
        return false;
    }
    auto created = NativePlumeExecutor::Create(*device, options_.executor);
    if (!created.object)
    {
        error = created.refusal ? std::string("native_executor=plume cannot run on this device: ") + created.refusal : std::string("native Plume executor creation failed");
        return false;
    }
    executor_ = std::move(created.object);
    executor_->SetOutputPublisher([this, publisher = std::move(publisher)](NativeOutputHandle output, NativeOutputCompletion completion) -> std::shared_ptr<NativeOutputLease>
                                  {
                                      if (afterStream_.load(std::memory_order_acquire) || failedFlag_.load(std::memory_order_acquire))
                                          return nullptr;
                                      return publisher(std::move(output), std::move(completion));
                                  });
    castable_.store(device->getCapabilities().castableFormats, std::memory_order_relaxed);
    timeline_ = std::make_shared<NativePlumeForwardingTimeline>(&executor_->Timeline());
    wake_     = std::make_unique<NativePlumeCompletionWake>(*timeline_, [this]
                                                            {
                                                            {
                                                                std::lock_guard lock(mutex_);
                                                                retireHint_ = true;
                                                            }
                                                            cv_.notify_all();
                                                            Notify();
                                                            });
    {
        std::lock_guard lock(mutex_);
        running_  = true;
        stopping_ = false;
        failed_   = false;
    }
    if (options_.offthreadRelease)
        release_.Start([]
                       {
#if defined(_WIN32)
                           SetThreadDescription(GetCurrentThread(), L"NativePlumeRelease");
                           SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
                       });
#if defined(_WIN32)
    // A duplicate stays valid after the thread ends, so a late snapshot never reads a closed handle.
    if (options_.admissionDiagnostics)
        if (const auto handle = release_.NativeHandle())
        {
            HANDLE duplicate = nullptr;
            if (DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &duplicate, THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0))
            {
                std::lock_guard lock(mutex_);
                releaseThreadHandle_ = duplicate;
            }
        }
#endif
    thread_ = std::thread(&NativePlumeProducer::Run, this);
    return true;
}

std::shared_ptr<NativeGpuTimeline> NativePlumeProducer::AcquireStreamTimeline() const
{
    return timeline_;
}

bool NativePlumeProducer::QueueFrame(NativeRenderFrame frame, std::shared_future<NativeDrawReplayResult>& completion, std::string& error)
{
    return Enqueue(std::move(frame), false, completion, error);
}

bool NativePlumeProducer::QueuePasses(NativeRenderFrame passes, std::shared_future<NativeDrawReplayResult>& recording, std::string& error)
{
    return Enqueue(std::move(passes), true, recording, error);
}

bool NativePlumeProducer::Enqueue(NativeRenderFrame frame, bool prefix, std::shared_future<NativeDrawReplayResult>& future, std::string& error)
{
    future = {};
    error.clear();
    const bool tail = !prefix && frame.continuedPrefixPasses != 0;
    if (!prefix && !tail && !ValidateNativeRenderFrame(frame, error))
        return false;
    if (frame.typedGuestWords && !castable_.load(std::memory_order_relaxed))
    {
        error = "render frame typed guest-word views need castable storage the device lacks";
        return false;
    }
    Request request;
    request.settlement = std::make_shared<Settlement>();
    request.prefix     = prefix;
    request.bytes      = NativePlumeFrameBytes(frame);
    request.frame      = std::move(frame);
    auto result        = request.settlement->promise.get_future().share();

    // Logged once the producer lock is released, on every exit.
    struct EventLog
    {
        std::string text;

        ~EventLog()
        {
            if (text.empty())
                return;
            try
            {
                REXLOG_INFO("Native Plume admission wait: {}", text);
            }
            catch (...)
            {
            }
        }
    } event;

    {
        std::unique_lock lock(mutex_);
        if (request.bytes == kNativePlumeFrameBytesUnknown)
        {
            if (queuedChainOpen_ || tail)
                FailLocked(kNativePlumeProducerFailed);
            error = kNativePlumeProducerUncounted;
            return false;
        }
        if (request.bytes > kNativePlumeRequestBytes)
        {
            if (queuedChainOpen_ || tail)
                FailLocked(kNativePlumeProducerFailed);
            error = kNativePlumeProducerTooLarge;
            return false;
        }
        const auto unavailable = [this]
        {
            return !running_ || stopping_ || failed_;
        };
        if (options_.admissionDiagnostics)
        {
            struct Observer
            {
                NativePlumeProducer&         self;
                bool                         prefix;
                std::string&                 text;
                NativePlumeAdmissionSnapshot start;

                void Begin() noexcept
                {
                    start = self.SnapshotLocked();
                }

                void End(NativePlumeAdmissionStats::Cause cause, std::uint64_t nanoseconds) noexcept
                {
                    if (std::chrono::nanoseconds(nanoseconds) < self.options_.admissionEventThreshold)
                        return;
                    ++self.slotRelease_.waitEvents;
                    try
                    {
                        text            = FormatNativePlumeAdmissionWait(nanoseconds, cause, prefix, start, self.SnapshotLocked());
                        self.lastEvent_ = text;
                    }
                    catch (...)
                    {
                    }
                }
            } observer{ *this, prefix, event.text, {} };

            admission_.Wait(lock, cv_, prefix, unavailable, observer);
        }
        else
            admission_.Wait(lock, cv_, prefix, unavailable);
        if (!running_ || stopping_ || failed_)
        {
            error = kNativePlumeProducerUnavailable;
            return false;
        }
        // Admit cannot throw, so a push_back that does leaves nothing held.
        const auto bytes = request.bytes;
        queue_.push_back(std::move(request));
        admission_.Admit(prefix, bytes);
        queuedChainOpen_ = prefix;
    }
    cv_.notify_all();
    future = std::move(result);
    return true;
}

NativeDrawReplayResult NativePlumeProducer::SubmitFrame(NativeRenderFrame frame)
{
    NativeDrawReplayResult result;
    result.outputPath = frame.outputPath;
    std::shared_future<NativeDrawReplayResult> completion;
    if (!QueueFrame(std::move(frame), completion, result.error))
        return result;
    return completion.get();
}

void NativePlumeProducer::RequestStop()
{
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        CancelQueuedLocked(kNativePlumeProducerStopped);
    }
    cv_.notify_all();
}

bool NativePlumeProducer::Shutdown()
{
    std::lock_guard serial(shutdownMutex_);
    if (shutDown_)
        return clean_;
    shutDown_ = true;
    RequestStop();
    if (thread_.joinable())
        thread_.join();
    // The stream thread is gone, so what was handed over is destroyed here, before the executor goes.
    release_.Stop();
    if (wake_)
        wake_->Stop();
    if (executor_)
    {
        // Detach the forwarding timeline before the executor releases its own. It reports complete only what
        // the stream's drain proved; anything else reads as lost.
        const bool proven = streamIdle_ && !executor_->Lost();
        if (timeline_)
        {
            if (proven)
                timeline_->Detach(executor_->PlumeTimeline().Submitted());
            else
                timeline_->MarkLost();
        }
        clean_ = executor_->Shutdown();
        executor_.reset();
    }
    return clean_;
}

bool NativePlumeProducer::AttachPipelinePrecache(std::shared_ptr<NativePipelinePrecache> precache)
{
    if (!options_.pipelinePrecache || !precache)
        return false;
    {
        std::lock_guard lock(mutex_);
        if (stopping_ || failed_)
            return false;
        pendingPrecache_ = std::move(precache);
        retireHint_      = true;
    }
    cv_.notify_all();
    return true;
}

void NativePlumeProducer::SetCompletionNotify(std::function<void()> notify)
{
    // Waits for a call in progress, so the caller may free what the old hook uses once this returns.
    std::lock_guard lock(notifyMutex_);
    notify_ = std::move(notify);
}

NativePlumeExecutorStats NativePlumeProducer::ExecutorStats() const
{
    std::lock_guard lock(statsMutex_);
    return published_;
}

NativePlumeAdmissionStats NativePlumeProducer::AdmissionStats() const noexcept
{
    return admission_.Stats();
}

std::uint64_t NativePlumeProducer::AdmittedBytes() const
{
    std::lock_guard lock(mutex_);
    return admission_.Bytes();
}

std::size_t NativePlumeProducer::AdmissionWaiters() const
{
    std::lock_guard lock(mutex_);
    return admission_.Blocked();
}

NativePlumeProducerCounts NativePlumeProducer::Counts() const noexcept
{
    NativePlumeProducerCounts counts;
    counts.framesRetired = framesRetired_.load(std::memory_order_relaxed);
    return counts;
}

void NativePlumeProducer::Run()
{
#if defined(_WIN32)
    SetThreadDescription(GetCurrentThread(), L"NativePlumeStream");
    streamThreadId_.store(GetCurrentThreadId(), std::memory_order_relaxed);
#endif
    bool                                    timingApplied = false;
    std::shared_ptr<NativePipelinePrecache> precache;
    try
    {
        for (;;)
        {
            if (const bool timing = timing_.load(std::memory_order_relaxed); timing != timingApplied)
            {
                executor_->SetTiming(timing);
                timingApplied = timing;
            }
            // Cleared before the look, so a completion that lands after it keeps the next sleep short.
            {
                std::lock_guard hint(mutex_);
                retireHint_ = false;
                if (options_.pipelinePrecache && pendingPrecache_)
                    precache = std::move(pendingPrecache_);
            }
            if (options_.pipelinePrecache && precache)
                executor_->AttachPipelinePrecache(std::move(precache));
            SetStreamState(NativePlumeStreamState::Retire);
            const auto retired = executor_->Retire(false, {});
            PublishCounts();
            std::unique_lock lock(mutex_);
            if (retired.lost)
                FailLocked("native device lost");
            if (failed_ || stopping_)
                break;
            if (queue_.empty())
            {
                SetStreamState(executor_->InFlight() ? NativePlumeStreamState::IdleGpu : NativePlumeStreamState::Idle);
                const NativePlumeExecutor::StageScope idle(*executor_, executor_->InFlight() ? NativePlumeStage::IdleGpu : NativePlumeStage::Idle);
                const auto                            ready = [this]
                {
                    return !queue_.empty() || stopping_ || failed_ || retireHint_;
                };
                if (executor_->InFlight())
                    cv_.wait_for(lock, kRetireSlice, ready);
                else
                    cv_.wait(lock, ready);
                continue;
            }
            Request request = std::move(queue_.front());
            queue_.pop_front();
            if (options_.pipelinePrecache && pendingPrecache_)
                precache = std::move(pendingPrecache_);
            if (options_.admissionDiagnostics || options_.handoffSlotRelease)
            {
                if (options_.admissionDiagnostics)
                    ++streamHolds_[request.prefix ? 1 : 0];
                SetStreamState(NativePlumeStreamState::Record);
                lock.unlock();
                if (options_.pipelinePrecache && precache)
                    executor_->AttachPipelinePrecache(std::move(precache));
                const bool recorded = Execute(request);
                FinishRequest(request, recorded, lock);
                continue;
            }
            lock.unlock();
            if (options_.pipelinePrecache && precache)
                executor_->AttachPipelinePrecache(std::move(precache));
            const auto bytes    = request.bytes;
            const auto prefix   = request.prefix;
            const bool recorded = Execute(request);
            // Recorded frames hold only CPU owners, so the release thread may destroy them; a refused or canceled
            // frame is destroyed here. Its bytes stay charged until it is destroyed.
            const bool handed = recorded && release_.Release(request.frame, [this, prefix, bytes]
                                                             {
                                                                 {
                                                                     std::lock_guard lock(mutex_);
                                                                     admission_.Release(prefix, bytes);
                                                                 }
                                                                 cv_.notify_all();
                                                             });
            request           = {};
            PublishCounts();
            lock.lock();
            if (!handed)
            {
                admission_.Release(prefix, bytes);
                cv_.notify_all();
            }
        }
    }
    catch (...)
    {
        std::lock_guard lock(mutex_);
        FailLocked("native Plume draw stream failed with an exception");
    }
    bool idle = false;
    try
    {
        idle = executor_->Drain(std::chrono::steady_clock::now() + options_.executor.waitTimeout);
        PublishCounts();
    }
    catch (...)
    {
    }
    streamIdle_ = idle;
    // What the executor completes from here on runs inside Shutdown.
    afterStream_.store(true, std::memory_order_release);
    {
        std::lock_guard lock(mutex_);
        running_ = false;
        CancelQueuedLocked(failed_ ? kNativePlumeProducerFailed : kNativePlumeProducerStopped);
    }
    cv_.notify_all();
}

void NativePlumeProducer::FinishRequest(Request& request, bool recorded, std::unique_lock<std::mutex>& lock)
{
    const auto        bytes         = request.bytes;
    const auto        prefix        = request.prefix;
    const std::size_t kind          = prefix ? 1 : 0;
    const bool        diagnostic    = options_.admissionDiagnostics;
    const bool        slotAtHandoff = options_.handoffSlotRelease;
    const auto        recordedAt    = diagnostic ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    SetStreamState(NativePlumeStreamState::Release);
    if (options_.beforeHandoff)
        options_.beforeHandoff();
    // Diagnostics without slotAtHandoff, under mutex_: the stream counts the charge as handed only after a
    // successful hand-over, and a callback that runs before that takes the charge from the stream's count.
    enum class Holder
    {
        Stream,
        Handed,
        Released
    };
    std::shared_ptr<Holder> holder;
    bool                    handed = false;
    try
    {
        if (recorded && diagnostic && !slotAtHandoff)
            holder = std::make_shared<Holder>(Holder::Stream);
        std::function<void()> after = [this, prefix, bytes, kind, slotAtHandoff, recordedAt, holder]
        {
            {
                std::lock_guard guard(mutex_);
                if (slotAtHandoff)
                    admission_.ReleaseBytes(bytes);
                else
                {
                    admission_.Release(prefix, bytes);
                    if (holder)
                    {
                        --(*holder == Holder::Handed ? handedHolds_ : streamHolds_)[kind];
                        *holder = Holder::Released;
                        slotRelease_.Add(NanosecondsSince(recordedAt));
                    }
                }
            }
            if (!slotAtHandoff)
                cv_.notify_all();
        };
        handed = recorded && release_.Release(request.frame, std::move(after));
    }
    catch (...)
    {
        holder.reset();
    }
    request = {};
    PublishCounts();
    lock.lock();
    if (!handed)
    {
        admission_.Release(prefix, bytes);
        if (diagnostic)
        {
            --streamHolds_[kind];
            if (recorded)
                slotRelease_.Add(NanosecondsSince(recordedAt));
        }
    }
    else if (slotAtHandoff)
    {
        admission_.ReleaseSlot(prefix);
        if (diagnostic)
        {
            --streamHolds_[kind];
            slotRelease_.Add(NanosecondsSince(recordedAt));
        }
    }
    else
    {
        if (holder && *holder == Holder::Stream)
        {
            --streamHolds_[kind];
            ++handedHolds_[kind];
            *holder = Holder::Handed;
        }
        return;
    }
    cv_.notify_all();
}

NativePlumeAdmissionSnapshot NativePlumeProducer::SnapshotLocked() const noexcept
{
    NativePlumeAdmissionSnapshot state;
    state.stream            = streamState_.load(std::memory_order_relaxed);
    const auto release      = release_.Snapshot();
    state.releaseThread     = release.running;
    state.releaseQueued     = release.queued;
    state.releaseDestroying = release.destroying;
    state.releaseDestroyed  = release.destroyed;
#if defined(_WIN32)
    FILETIME created, exited, kernel, user;
    if (releaseThreadHandle_ && GetThreadTimes(releaseThreadHandle_, &created, &exited, &kernel, &user))
    {
        const auto ticks = [](const FILETIME& time)
        {
            return (std::uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        };
        state.releaseCpuNanoseconds = (ticks(kernel) + ticks(user)) * 100;
        state.releaseCpuKnown       = true;
    }
#endif
    state.requests  = admission_.Requests();
    state.terminals = admission_.Terminals();
    state.bytes     = admission_.Bytes();
    for (const auto& queued : queue_)
        ++(queued.prefix ? state.queuedPackets : state.queuedTerminals);
    state.streamTerminals = streamHolds_[0];
    state.streamPackets   = streamHolds_[1];
    state.handedTerminals = handedHolds_[0];
    state.handedPackets   = handedHolds_[1];
    return state;
}

NativePlumeSlotReleaseStats NativePlumeProducer::SlotReleaseStats() const
{
    std::lock_guard lock(mutex_);
    return slotRelease_;
}

std::string NativePlumeProducer::LastAdmissionWaitEvent() const
{
    std::lock_guard lock(mutex_);
    return lastEvent_;
}

NativePlumeAdmissionSnapshot NativePlumeProducer::AdmissionSnapshot() const
{
    std::lock_guard lock(mutex_);
    return SnapshotLocked();
}

void NativePlumeProducer::Reject(const std::shared_ptr<Settlement>& settlement, std::string error, bool breaksStream, std::uint64_t submittedFence)
{
    NativeDrawReplayResult result;
    result.error               = std::move(error);
    result.submittedFenceValue = submittedFence;
    Settle(settlement, std::move(result));
    if (breaksStream)
    {
        std::lock_guard lock(mutex_);
        FailLocked(kNativePlumeProducerFailed);
    }
}

// True when the frame was submitted to the executor.
bool NativePlumeProducer::Execute(Request& request)
{
    const auto                                     settlement = request.settlement;
    const auto&                                    frame      = request.frame;
    const bool                                     prefix     = request.prefix;
    std::optional<NativePlumeExecutor::StageScope> admission;
    admission.emplace(*executor_, NativePlumeStage::Admission);
    try
    {
        {
            std::lock_guard lock(mutex_);
            if (failed_ || stopping_)
            {
                NativeDrawReplayResult canceled;
                canceled.error = failed_ ? kNativePlumeProducerFailed : kNativePlumeProducerStopped;
                Settle(settlement, std::move(canceled));
                return false;
            }
        }
        const bool  tail         = !prefix && frame.continuedPrefixPasses != 0;
        const bool  chainTouched = prefix || tail || chainOpen_;
        std::string error;
        bool        valid = true;
        if (prefix)
        {
            if (!chainOpen_)
                ResetChain();
            valid = chain_.Append(frame, error, options_.validateMemo);
        }
        else if (tail)
        {
            if (!chainOpen_)
            {
                error = "native terminal continues a prefix the renderer does not hold";
                valid = false;
            }
            else
            {
                valid      = chain_.FinishTerminal(frame, error, options_.validateMemo);
                chainOpen_ = false;
            }
        }
        else if (chainOpen_)
        {
            error = "terminal native graph must continue the recorded prefix as a tail";
            valid = false;
        }
        if (!valid)
        {
            chainOpen_ = false;
            Reject(settlement, std::move(error), true, 0);
            return false;
        }
        // Inside a prefix chain a refusal breaks the chain.
        if (const char* refusal = NativePlumeFrameRefusal(frame))
        {
            chainOpen_ = false;
            Reject(settlement, plume_exec::Cannot(refusal), chainTouched, 0);
            return false;
        }
        NativePlumeSubmission submission;
        const auto            completion = [this, settlement, prefix](NativePlumeFrameOutcome& outcome)
        {
            if (prefix)
                PrefixRetired(outcome);
            else
                SettleOutcome(settlement, outcome);
        };
        admission.reset();
        const auto before = executor_->PlumeTimeline().Submitted();
        try
        {
            const auto cancelled = [this]
            {
                std::lock_guard lock(mutex_);
                return failed_ || stopping_;
            };
            submission = prefix ? executor_->ExecutePrefix(frame, completion, cancelled) : executor_->Execute(frame, completion, cancelled);
        }
        catch (const std::exception& exception)
        {
            submission.error = std::string("native Plume executor threw: ") + exception.what();
        }
        catch (...)
        {
            submission.error = "native Plume executor threw";
        }
        if (submission.submitted)
        {
            chainOpen_ = prefix;
            if (prefix)
            {
                // The recording settles at submission, like the raw packet's: success, and
                // the value of its list, which is not a completion claim.
                NativeDrawReplayResult recorded;
                recorded.success              = true;
                recorded.completionFenceValue = submission.value;
                recorded.rawReadbacks         = std::move(submission.rawReadbacks);
                Settle(settlement, std::move(recorded));
            }
            return true;
        }
        if (submission.cancelled)
        {
            bool failed;
            {
                std::lock_guard lock(mutex_);
                failed = failed_;
            }
            chainOpen_ = false;
            Reject(settlement, failed ? kNativePlumeProducerFailed : kNativePlumeProducerStopped, false, 0);
            return false;
        }
        // Past admission every failure ends the stream, whether or not the queue saw
        // the frame: a queue refusal or an output slot that timed out is strict.
        const auto after = executor_->PlumeTimeline().Submitted();
        chainOpen_       = false;
        Reject(settlement, submission.error.empty() ? std::string("native Plume executor did not run the frame") : std::move(submission.error), true, std::max<std::uint64_t>(std::max(after, before), 1));
    }
    catch (...)
    {
        chainOpen_ = false;
        Reject(settlement, "native Plume draw stream failed with an exception", true, std::max<std::uint64_t>(executor_->PlumeTimeline().Submitted(), 1));
    }
    return false;
}

void NativePlumeProducer::Settle(const std::shared_ptr<Settlement>& settlement, NativeDrawReplayResult result)
{
    if (!settlement->done.exchange(true))
        settlement->promise.set_value(std::move(result));
    Notify();
}

void NativePlumeProducer::SettleOutcome(const std::shared_ptr<Settlement>& settlement, NativePlumeFrameOutcome& outcome)
{
    // After shutdown or a stream failure no successful outcome is reported; executor errors are kept.
    const bool closed = afterStream_.load(std::memory_order_acquire);
    bool       failed;
    {
        std::lock_guard lock(mutex_);
        failed = failed_;
    }
    NativeDrawReplayResult result;
    const bool             copied = outcome.success && !closed && !failed;
    if (copied)
    {
        result.success              = true;
        result.completionFenceValue = outcome.value;
        result.presenterToken       = outcome.presenterToken;
        MoveOutcomeOutput(outcome, result);
    }
    if (!copied)
    {
        result.error               = outcome.success ? (closed ? kNativePlumeProducerStopped : kNativePlumeProducerFailed) : outcome.error;
        result.submittedFenceValue = outcome.value;
    }
    const bool success = result.success;
    Settle(settlement, std::move(result));
    if (!success)
    {
        std::lock_guard lock(mutex_);
        FailLocked(kNativePlumeProducerFailed);
    }
}

void NativePlumeProducer::ResetChain()
{
    // The old state keeps owners alive after the frames that brought them have released their charge,
    // and those bytes cannot be measured exactly, so it is destroyed here, never handed to the release thread.
    chain_ = NativeRenderFramePrefixState{};
}

void NativePlumeProducer::PrefixRetired(const NativePlumeFrameOutcome& outcome)
{
    if (outcome.success)
        return;
    std::lock_guard lock(mutex_);
    FailLocked(kNativePlumeProducerFailed);
}

void NativePlumeProducer::FailLocked(const char* text)
{
    if (!failed_)
    {
        failed_ = true;
        failedFlag_.store(true, std::memory_order_release);
        CancelQueuedLocked(text);
    }
    cv_.notify_all();
}

void NativePlumeProducer::CancelQueuedLocked(const char* text)
{
    while (!queue_.empty())
    {
        NativeDrawReplayResult canceled;
        canceled.error = text;
        admission_.Release(queue_.front().prefix, queue_.front().bytes);
        Settle(queue_.front().settlement, std::move(canceled));
        queue_.pop_front();
    }
}

void NativePlumeProducer::Notify() noexcept
{
    try
    {
        // The hook never waits on the producer, so holding the lock across it is brief.
        std::lock_guard lock(notifyMutex_);
        if (notify_)
            notify_();
    }
    catch (...)
    {
    }
}

void NativePlumeProducer::PublishCounts() noexcept
{
    if (!executor_)
        return;
    const auto& stats = executor_->Stats();
    if (timing_.load(std::memory_order_relaxed))
    {
        std::lock_guard lock(statsMutex_);
        published_ = stats;
    }
    framesRetired_.store(stats.framesRetired, std::memory_order_relaxed);
}

} // namespace rerevved::gpu
