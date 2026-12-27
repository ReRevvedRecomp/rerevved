#include "native_app_session.h"
#include "gpu/native_executor.h"
#include "gpu/plume/native_pipeline_precache.h"
#include "gpu/plume/native_plume_helpers.h"
#include "gpu/plume/native_plume_producer.h"
#include "native_app_route.h"
#if REREVVED_DEVELOPER
#include "native_cadence_trace.h"
#endif

#if defined(_WIN32)
#include <d3d12.h>
#endif
#include <fstream>
#include <limits>
#include <rex/logging.h>
#include <string_view>
#include <thread>
#include <utility>

namespace rerevved::gpu
{

#if REREVVED_DEVELOPER
namespace
{

class TraceFile final : public NativeAppEventSink
{
public:
    bool Open(const std::filesystem::path& path)
    {
        file_.open(path);
        return bool(file_);
    }

    void Event(const char* name, std::uint64_t frame, std::uint64_t value) override
    {
        std::lock_guard lock(mutex_);
        file_ << "[[event]]\nname = '" << name << "'\nframe = " << frame << "\nvalue = " << value << "\n";
    }

    void Flush() override
    {
        std::lock_guard lock(mutex_);
        file_.flush();
    }

private:
    std::mutex    mutex_;
    std::ofstream file_;
};

} // namespace

std::shared_ptr<NativeAppEventSink> OpenNativeAppTraceFile(const std::filesystem::path& path, std::string& error)
{
    if (std::filesystem::exists(path))
    {
        error = "native_present_trace must name a new file";
        return {};
    }
    auto file = std::make_shared<TraceFile>();
    if (!file->Open(path))
    {
        error = "could not open native_present_trace";
        return {};
    }
    return file;
}
#endif

std::shared_ptr<NativeAppSession> NativeAppSession::Create(void* window, std::optional<NativeRenderFrame> frame, std::shared_ptr<NativeAppEventSink> events, const std::filesystem::path& pipelineCacheFile, std::string& error)
{
    return create(window, std::move(frame), false, std::move(events), pipelineCacheFile, error);
}

std::shared_ptr<NativeAppSession> NativeAppSession::CreateGuest(void* window, std::shared_ptr<NativeAppEventSink> events, const std::filesystem::path& pipelineCacheFile, std::string& error)
{
    return create(window, std::nullopt, true, std::move(events), pipelineCacheFile, error);
}

std::shared_ptr<NativeAppSession> NativeAppSession::create(void* window, std::optional<NativeRenderFrame> frame, bool guest, std::shared_ptr<NativeAppEventSink> events, const std::filesystem::path& pipelineCacheFile, std::string& error)
{
    auto state     = std::make_shared<NativeAppSession>();
    state->events_ = std::move(events);
    NativePresentationConfig config;
    config.nativeWindow      = window;
    config.idleCanvas        = !frame.has_value();
    config.api               = SelectedNativeApi();
    config.pipelineCacheFile = pipelineCacheFile;
    if (!window)
    {
        error = "no usable window: native window creation failed";
        state->Event("unavailable");
        return {};
    }
    state->session_ = NativePresentation::Create(config, error);
    if (!state->session_)
    {
        state->Event(error.starts_with("no usable") ? "unavailable" : "startup_failed");
        return {};
    }
    state->graphics_      = state->session_->GraphicsDevice();
    const bool vulkanHost = state->graphics_.backend == NativeGraphicsBackend::Vulkan;
    if (vulkanHost ? (!state->graphics_.plumeDevice || !state->graphics_.plumeQueue || SelectedNativeExecutor() != NativeExecutor::Plume) : (state->graphics_.backend != NativeGraphicsBackend::D3D12 || !state->graphics_.device))
    {
        error = "native producer has no device it can run on for this graphics API";
        state->Event("startup_failed");
        return {};
    }
    if (!vulkanHost)
    {
#if defined(_WIN32)
        static_cast<ID3D12Device*>(state->graphics_.device)->AddRef(); // Keep the device alive through UI-thread overlay teardown.
#else
        error = "native producer cannot use D3D12 off Windows";
        state->Event("startup_failed");
        return {};
#endif
    }
    state->frame_ = std::move(frame);
    state->guest_ = guest;
    if (!state->frame_ && !guest)
    {
        state->Event("startup_idle");
        return state;
    }
    const auto                 publisher      = state->session_->Publisher(1);
    NativeTitleOutputPublisher titlePublisher = [owner = state.get(), publisher](auto output, auto completion)
    {
        auto lease = publisher(output, completion);
        if (lease)
        {
#if REREVVED_DEVELOPER
            cadence::Publish(lease->Token(), lease->GammaGeneration());
#endif
            owner->Event("published", lease->Token(), lease->GammaGeneration());
        }
        return lease;
    };
    if (SelectedNativeExecutor() == NativeExecutor::Plume)
    {
        auto options                            = NativePlumeProducer::DefaultOptions();
        options.executor.resources.shaderFormat = NativePlumeShaderFormatFor(SelectedNativeApi());
        options.executor.sharedQueue            = vulkanHost ? state->graphics_.plumeQueue : nullptr;
        state->plume_                           = std::make_unique<NativePlumeProducer>(options);
        if (!state->plume_->Start(error, state->graphics_.plumeDevice, std::move(titlePublisher)))
        {
            state->Event("startup_failed");
            return {};
        }
    }
    else if (!state->producer_.StartTitleDrawStream(error, state->graphics_, std::move(titlePublisher)))
    {
        state->Event("startup_failed");
        return {};
    }
    if (guest)
    {
        state->timeline_ = state->plume_ ? state->plume_->AcquireStreamTimeline() : state->producer_.AcquireStreamTimeline();
        if (!state->timeline_)
        {
            error = "native guest producer has no stream fence";
            state->Event("startup_failed");
            return {};
        }
    }
    state->Event(guest ? "startup_guest" : "startup");
    return state;
}

NativeAppSession::~NativeAppSession()
{
    if (plume_)
    {
        // The executor goes before the host that owns the device. One that could not prove
        // the GPU idle leaked its objects, so the host is neither shut down nor destroyed.
        if (!ShutdownPlume(std::chrono::steady_clock::now() + std::chrono::seconds(1)))
            (void)session_.release();
        plume_.reset();
    }
    producer_.Shutdown();
    session_.reset();
    timeline_.reset();
#if defined(_WIN32)
    if (graphics_.backend == NativeGraphicsBackend::D3D12 && graphics_.device)
        static_cast<ID3D12Device*>(graphics_.device)->Release();
#endif
}

bool NativeAppSession::ShutdownPlume(std::chrono::steady_clock::time_point saveBy)
{
    const bool idle = plume_->Shutdown();
    // Only a clean end is recorded: a device loss or leak leaves the earlier file as it was. One
    // save; saveBy limits only its lock wait.
    if (idle && precache_ && precache_->GetOptions().record && !precacheFile_.empty() && !precacheSaved_.exchange(true))
    {
        if (std::string saveError; precache_->SaveRecorded(precacheFile_, saveError, NativePipelineKeySaveWait(saveBy)))
        {
            const auto stats = precache_->Stats();
            REXLOG_INFO("Native pipeline precache: saved {} (recorded_this_session={}, created={}, adopted={}, waits={}, failures={}, mismatches={})",
                        precacheFile_.string(),
                        stats.recorded,
                        stats.created,
                        stats.adopted,
                        stats.waits,
                        stats.failures,
                        stats.mismatches);
        }
        else
            REXLOG_WARN("Native pipeline precache: the recorded keys were not written: {}", saveError);
    }
    if (!idle && !hostLeaked_.exchange(true))
        REXLOG_ERROR("native_executor=plume could not prove the GPU idle; the presentation host and its device are leaked");
    return idle;
}

bool NativeAppSession::QueueFrame(NativeRenderFrame frame, std::shared_future<NativeDrawReplayResult>& completion, std::string& error)
{
    completion = {};
    if (!guest_)
    {
        error = "native session has no guest producer";
        return false;
    }
    if (plume_)
        return plume_->QueueFrame(std::move(frame), completion, error);
    std::shared_ptr<NativeRenderFrameTicket> ticket;
    if (!producer_.QueueRenderFrame(std::move(frame), ticket, error))
        return false;
    completion = ticket->Completion();
    return true;
}

bool NativeAppSession::QueuePasses(NativeRenderFrame passes, std::shared_future<NativeDrawReplayResult>& recording, std::string& error)
{
    recording = {};
    if (!guest_)
    {
        error = "native session has no guest producer";
        return false;
    }
    if (plume_)
        return plume_->QueuePasses(std::move(passes), recording, error);
    return producer_.QueueRenderFramePasses(std::move(passes), recording, error);
}

std::uint64_t NativeAppSession::CompletedFence() const
{
    return timeline_->Completed();
}

std::uint64_t NativeAppSession::WaitFence(std::uint64_t value, std::chrono::steady_clock::time_point deadline) const
{
    return timeline_->Wait(value, deadline);
}

void NativeAppSession::SetCompletionNotify(std::function<void()> notify)
{
    if (plume_)
        return plume_->SetCompletionNotify(std::move(notify));
    producer_.SetCompletionNotify(std::move(notify));
}

bool NativeAppSession::StartPipelinePrecache(std::shared_ptr<NativePipelinePrecache> precache, const std::filesystem::path& recordedFile, std::string& error)
{
    if (!plume_->AttachPipelinePrecache(precache))
    {
        error = "the Plume producer was not made for a pipeline precache or is stopping";
        return false;
    }
    precache_     = std::move(precache);
    precacheFile_ = recordedFile;
    return true;
}

std::shared_ptr<const NativePipelinePrecache> NativeAppSession::PipelinePrecache() const
{
    return precache_;
}

#if REREVVED_DEVELOPER
NativeDrawReplayTimingStats NativeAppSession::ProducerTiming() const noexcept
{
    if (plume_)
    {
        const auto                  executor = plume_->ExecutorStats();
        const auto&                 timing   = executor.timing;
        NativeDrawReplayTimingStats stats;
        stats.recordedDraws            = executor.drawsRecorded;
        stats.queueSubmissions         = executor.batchesSubmitted;
        stats.chunkSubmissions         = executor.batchSplits;
        stats.recordingNanoseconds     = timing.recordingNs;
        stats.fenceWaitNanoseconds     = timing.fenceWaitNs;
        stats.textureUploadNanoseconds = timing.textureUploadNs;
        stats.drawUploadNanoseconds    = timing.drawUploadNs;
        stats.pipelineNanoseconds      = timing.pipelineNs;
        stats.surfaceConversions       = executor.surfaceConversions;
        stats.streamThreadId           = plume_->StreamThreadId();
        static_assert(kPlumePhaseCount == NativeDrawReplayTimingStats::kRecordingPhases.size());
        stats.recordingPhaseNanoseconds    = timing.phaseNs;
        stats.drawUploadBytes              = timing.uploadBytes;
        stats.uploadSplitNanoseconds[0]    = timing.uploadSplitNs[0];
        stats.uploadSplitNanoseconds[2]    = timing.uploadSplitNs[1];
        stats.uploadSplitNanoseconds[3]    = timing.uploadSplitNs[2];
        stats.uploadSplitNanoseconds[4]    = timing.uploadSplitNs[3];
        stats.constantRepeatPreviousBytes  = timing.constantRepeatPreviousBytes;
        stats.residentHits                 = timing.residentHits;
        stats.residentBytesAvoided         = timing.residentBytesAvoided;
        stats.residentMisses               = timing.residentMisses;
        stats.residentCopyBytes            = timing.residentCopyBytes;
        stats.residentFallbacks            = timing.residentFallbacks;
        stats.residentFallbackReasons      = timing.residentFallbackReasons;
        stats.residentEvictions            = executor.residentEvictions;
        stats.residentExpiries             = executor.residentExpiries;
        stats.residentClears               = executor.residentClears;
        stats.residentInitFailures         = executor.residentInitFailures;
        stats.residentBytes                = executor.residentBytes;
        stats.residentEntries              = executor.residentEntries;
        stats.residentPayloadBytes         = executor.residentPayloadBytes;
        stats.residentRetiredBytes         = executor.residentRetiredBytes;
        stats.residentIndexHits            = timing.residentIndexHits;
        stats.residentIndexBytesAvoided    = timing.residentIndexBytesAvoided;
        stats.residentIndexMisses          = timing.residentIndexMisses;
        stats.residentIndexCopyBytes       = timing.residentIndexCopyBytes;
        stats.residentIndexFallbacks       = timing.residentIndexFallbacks;
        stats.residentIndexFallbackReasons = timing.residentIndexFallbackReasons;
        stats.residentIndexEvictions       = executor.residentIndexEvictions;
        stats.residentIndexExpiries        = executor.residentIndexExpiries;
        stats.residentIndexClears          = executor.residentIndexClears;
        stats.residentIndexInitFailures    = executor.residentIndexInitFailures;
        stats.residentIndexUploadFailures  = executor.residentIndexUploadFailures;
        stats.residentIndexBytes           = executor.residentIndexBytes;
        stats.residentIndexEntries         = executor.residentIndexEntries;
        stats.residentIndexPayloadBytes    = executor.residentIndexPayloadBytes;
        stats.residentIndexRetiredBytes    = executor.residentIndexRetiredBytes;
        static_assert(kNativePlumeBindKinds == NativeDrawReplayTimingStats::kBindKinds.size());
        stats.bindCounts             = timing.bindCounts;
        stats.bindRepeats            = timing.bindRepeats;
        stats.bindSkips              = timing.bindSkips;
        stats.pipelineLookups        = timing.pipelineLookups;
        stats.textureOutcomes[0]     = executor.textureUploadReuses;
        stats.textureOutcomes[1]     = executor.textureStoreMatches;
        stats.textureOutcomes[2]     = timing.frameTextureSamples;
        stats.textureOutcomes[3]     = executor.textureUploads;
        stats.textureOutcomeBytes[3] = timing.textureUploadBytes;
        stats.srvTableReuses         = timing.tableReuses;
        stats.textureSrvWrites       = timing.textureSrvWrites;
        const auto stage             = [&](NativePlumeStage plumeStage, const char* name)
        {
            std::size_t at = 0;
            while (at < NativeDrawReplayTimingStats::kStreamStages.size() && std::string_view(NativeDrawReplayTimingStats::kStreamStages[at]) != name)
                ++at;
            if (at < NativeDrawReplayTimingStats::kStreamStages.size())
                stats.streamStageNanoseconds[at] += timing.stageNs[static_cast<std::size_t>(plumeStage)];
        };
        stage(NativePlumeStage::Other, "other");
        stage(NativePlumeStage::Retire, "retire");
        stage(NativePlumeStage::Admission, "admission");
        stage(NativePlumeStage::FrameSetup, "frame_setup");
        stage(NativePlumeStage::Record, "pass_loop");
        stage(NativePlumeStage::Draw, "draw");
        stage(NativePlumeStage::Clears, "clears");
        stage(NativePlumeStage::Resolves, "resolves");
        stage(NativePlumeStage::Submit, "submit");
        stage(NativePlumeStage::Wait, "wait");
        stage(NativePlumeStage::Idle, "idle");
        stage(NativePlumeStage::IdleGpu, "idle_gpu");
        for (std::size_t at = 0; at < timing.stageNs.size(); ++at)
            if (at != static_cast<std::size_t>(NativePlumeStage::Idle) && at != static_cast<std::size_t>(NativePlumeStage::IdleGpu))
                stats.streamBusyNanoseconds += timing.stageNs[at];
        const auto admission                 = plume_->AdmissionStats();
        stats.streamQueueWaits               = admission.waits;
        stats.streamQueueWaitNanoseconds     = admission.waitNanoseconds;
        stats.streamQueueCauseWaits[0]       = admission.causeWaits[NativePlumeAdmissionStats::Slot];
        stats.streamQueueCauseNanoseconds[0] = admission.causeNanoseconds[NativePlumeAdmissionStats::Slot];
        stats.streamQueuePeakRequests        = admission.peakRequests;
        stats.streamQueuePeakTerminals       = admission.peakTerminals;
        // Only with the option: SlotReleaseStats takes the producer lock.
        if (plume_->AdmissionDiagnostics())
            stats.plumeSlotRelease = plume_->SlotReleaseStats();
        return stats;
    }
    return producer_.ReplayTimingStats();
}

NativeDrawReplayCacheStats NativeAppSession::ProducerCache() const noexcept
{
    if (plume_)
    {
        const auto                 executor = plume_->ExecutorStats();
        NativeDrawReplayCacheStats cache;
        cache.pipelineCreations       = executor.timing.pipelines;
        cache.textureCreations        = executor.timing.texturesCreated;
        cache.textureUploadCreations  = executor.timing.uploadBuffersCreated;
        cache.samplerTables           = executor.timing.samplerTableAdds;
        cache.samplerTableHits        = executor.timing.samplerTableReuses;
        cache.versionTextureHits      = executor.versionTextureHits;
        cache.versionTextureUploads   = executor.versionTextureUploads;
        cache.versionTextureEvictions = executor.versionTextureEvictions;
        cache.versionTextureBytes     = executor.versionTextureBytes;
        return cache;
    }
    return producer_.ReplayCacheStats();
}

void NativeAppSession::EnableProducerTiming(bool enabled) noexcept
{
    if (plume_)
    {
        plume_->SetTiming(enabled);
        return;
    }
    producer_.SetPipelineTiming(enabled);
}
#endif

bool NativeAppSession::ProducerCastableGuestWords() const noexcept
{
    if (plume_)
        return plume_->CastableGuestWordTextures();
    return producer_.CastableGuestWordTextures();
}

void NativeAppSession::Event(const char* name, std::uint64_t frame, std::uint64_t value)
{
    if (events_)
        events_->Event(name, frame, value);
}

void NativeAppSession::Start(Tick tick)
{
    std::thread([self = shared_from_this(), tick = std::move(tick)]
                {
                    self->run(tick);
                })
        .detach();
}

void NativeAppSession::SetOverlayMailbox(std::shared_ptr<NativeOverlayMailbox> mailbox)
{
    session_->SetOverlayMailbox(std::move(mailbox));
}

void NativeAppSession::FlushTrace()
{
    if (events_)
        events_->Flush();
}

void NativeAppSession::Advance()
{
    std::lock_guard lock(mutex_);
    advance_ = true;
    wake_.notify_all();
}

void NativeAppSession::RequestExtent(SurfaceExtent extent)
{
    std::lock_guard lock(mutex_);
    // The session can drop its own request for an empty client area, so a
    // repeated extent (a restore) is still forwarded; only the trace is deduplicated.
    session_->RequestExtent(extent);
    if (extent == requestedExtent_)
        return;
    requestedExtent_ = extent;
    zeroExtent_      = !extent.Valid();
    Event("resize", extent.width, extent.height);
}

void NativeAppSession::SetMinimized(bool minimized)
{
    std::lock_guard lock(mutex_);
    if (minimized_ == minimized)
        return;
    minimized_ = minimized;
    session_->SetMinimized(minimized);
    Event(minimized ? "suspend" : "restore");
}

void NativeAppSession::RequestRepaint()
{
    std::lock_guard lock(mutex_);
    repaint_ = true;
}

void NativeAppSession::run(Tick tick)
{
    NativeAppTrace trace;
    SurfaceExtent  lastExtent;
    for (;;)
    {
        bool minimized, repaint;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this]
                       {
                           return advance_ || stopping_;
                       });
            if (stopping_)
                break;
            advance_  = false;
            minimized = minimized_ || zeroExtent_;
            repaint   = std::exchange(repaint_, false);
        }
        PresentResult result;
        if (!minimized && frame_)
        {
            const auto submitted = plume_ ? plume_->SubmitFrame(*frame_) : producer_.SubmitRenderFrame(*frame_);
            if (!submitted.success)
            {
                Event("producer_failed");
                tick(result);
                continue;
            }
        }
        auto deadline = OperationDeadline::After(std::chrono::seconds(5));
        deadline      = OperationDeadline::At(std::min(deadline.Expiry(), drain_.GetCompletion().deadline.Expiry()));
#if REREVVED_DEVELOPER
        const auto cadenceBegin = cadence::Now();
#endif
        result = session_->PumpOnce(deadline);
        if (result.outcome == PresentOutcome::NoFrame && repaint)
            result = session_->Repaint(deadline);
#if REREVVED_DEVELOPER
        cadence::Present(cadenceBegin, result);
#endif
        if (events_)
        {
            trace.Observe(result, !frame_, [this](const char* name, std::uint64_t frame, std::uint64_t value)
                          {
                              Event(name, frame, value);
                          });
            const auto extent = session_->SwapChainExtent();
            if (extent != lastExtent)
                Event("surface", extent.width, extent.height);
            lastExtent = extent;
        }
        tick(result);
        // Hidden/occluded windows do not provide a blocking vsync cadence.
        std::unique_lock lock(mutex_);
        wake_.wait_for(lock, std::chrono::milliseconds(16), [this]
                       {
                           return stopping_;
                       });
    }
    bool       producerIdle = true;
    const bool drained      = drain_.Run([this, &producerIdle]
                                         {
                                        if (plume_)
                                            producerIdle = ShutdownPlume(drain_.GetCompletion().deadline.Expiry());
                                        else
                                            producer_.Shutdown();
                                        Event("producer_stopped");
                                         },
                                         [this, &producerIdle](OperationDeadline& deadline)
                                         {
                                        return producerIdle && session_->Shutdown(deadline).drained;
                                         });
    {
        std::lock_guard lock(mutex_);
        drained_  = drained;
        finished_ = true;
    }
    wake_.notify_all();
}

NativeAppDrain::Completion NativeAppSession::Close(std::function<void(bool)> completed, std::optional<OperationDeadline> shared)
{
    bool started;
    {
        std::lock_guard lock(mutex_);
        started = drain_.Start([this](OperationDeadline& deadline)
                               {
                                   session_->CloseAdmission(deadline);
                                   Event("close_admission");
                               },
                               [this]
                               {
                                   stopping_ = true;
                                   if (plume_)
                                       plume_->RequestStop();
                                   else
                                       producer_.RequestDrawStreamStop();
                               },
                               shared);
    }
    const auto completion = drain_.GetCompletion();
    if (started)
    {
        wake_.notify_all();
        std::thread([self = shared_from_this(), deadline = completion.deadline]
                    {
                        std::unique_lock lock(self->mutex_);
                        const bool       finished = self->wake_.wait_until(lock, deadline.Expiry(), [&]
                                                                           {
                                                                         return self->finished_;
                                                                           });
                        const bool       drained  = finished && self->drained_;
                        lock.unlock();
                        if (!drained)
                        {
                            (void)new std::shared_ptr<NativeAppSession>(self);
                        }
                        self->Event("shutdown", 0, drained ? 1 : 0);
#if REREVVED_DEVELOPER
                        std::string cadenceError;
                        if (!CloseNativeCadenceTrace(cadenceError))
                            REXLOG_ERROR("{}", cadenceError);
#endif
                        self->FlushTrace();
                        self->drain_.Complete(drained);
                    })
            .detach();
    }
    if (completed)
        drain_.Subscribe(std::move(completed));
    return completion;
}

} // namespace rerevved::gpu
