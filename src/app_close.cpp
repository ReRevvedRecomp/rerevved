
#include "app.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include <rex/logging.h>

#include "close_deadline.h"
#include "gpu/guest_d3d/hook_stop_scope.h"
#include "gpu/guest_d3d/native_scene_lane.h"
#include "gpu/guest_d3d/original_census.h"
#include "gpu/guest_gpu_service.h"
#include "gpu/present/native_close_sequence.h"

namespace rerevved
{

namespace
{

std::atomic<rex::ReXApp*> closeApp{ nullptr };

bool armCloseApp() noexcept
{
    auto* app = closeApp.load(std::memory_order_acquire);
    return app != nullptr && app->ArmCloseDeadline();
}

std::chrono::milliseconds remaining(std::chrono::steady_clock::time_point deadline)
{
    return std::max(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()),
                    std::chrono::milliseconds::zero());
}

} // namespace

class App::CloseHost final : public gpu::INativeCloseHost
{
public:
    explicit CloseHost(App& app)
    : app(app)
    {
    }

    gpu::ProducerGate WaitProducerGate(Clock::time_point deadline) override
    {
        if (!close_deadline::Committed())
            return gpu::ProducerGate::NotArmed;
        // The producer publishes its park without a lock, so this polls in short bounded waits.
        std::mutex              mutex;
        std::condition_variable never;
        for (;;)
        {
            if (gpu::guest_d3d::CloseGate::ProducerParked())
                return gpu::ProducerGate::Parked;
            const auto left = deadline - Clock::now();
            if (left <= Clock::duration::zero())
                return gpu::ProducerGate::Timeout;
            std::unique_lock lock(mutex);
            never.wait_for(lock, std::min<Clock::duration>(left, std::chrono::milliseconds(2)));
        }
    }

    gpu::ReceiptWait WaitOutstanding(Clock::time_point deadline, bool imagesOnlyEnds) override
    {
        if (!app.guestVideo)
            return gpu::ReceiptWait::Pending;
        bool imagesOnly = false;
        if (app.guestVideo->WaitForOutstandingEmpty(deadline, imagesOnlyEnds, &imagesOnly))
            return gpu::ReceiptWait::Empty;
        return imagesOnly ? gpu::ReceiptWait::ImagesOnly : gpu::ReceiptWait::Pending;
    }

    bool FenceAdmission(Clock::time_point deadline) override
    {
        if (!app.guestVideo)
            return false;
        // Draw admission first: the roots the sequencer already holds finish while the
        // completion worker still runs. The dispatcher is withdrawn, never destroyed.
        bool drawsFenced = true;
        if (app.nativeDraws)
        {
            gpu::guest_d3d::PublishSceneLane(*app.nativeDraws, nullptr);
            drawsFenced = gpu::guest_d3d::RemoveNativeDrawDispatcher(remaining(deadline));
        }
        const bool servicesFenced = app.guestVideo->FenceAdmission(deadline);
        return drawsFenced && servicesFenced;
    }

    gpu::HostJoins JoinWorkers(Clock::time_point deadline) override
    {
        gpu::HostJoins joins;
        if (!app.guestVideo)
            return joins;
        const auto threads = app.guestVideo->JoinHostThreads(deadline);
        joins.completion   = threads.completion;
        joins.vblank       = threads.vblank;
        joins.flush        = !app.nativeFrames || app.nativeFrames->StopFlushWorker(deadline);
        return joins;
    }

    gpu::HeldImageRelease ReleaseHeldImages() override
    {
        gpu::HeldImageRelease release;
        if (!app.nativeFrames)
        {
            release.ok = true;
            return release;
        }
        const auto result    = app.nativeFrames->ReleaseHeldImages();
        release.ok           = result.ok;
        release.released     = result.released;
        release.failedWrites = result.failedWrites;
        return release;
    }

    std::optional<gpu::completion::LedgerOutstanding> Outstanding() override
    {
        if (!app.guestVideo)
            return std::nullopt;
        // Guests are parked and the workers joined, so the ledger lock is free unless a host
        // completion callback holds it for a moment; a few short waits, then unknown.
        std::mutex              mutex;
        std::condition_variable never;
        for (int attempt = 0; attempt < kReceiptAttempts; ++attempt)
        {
            if (auto owed = app.guestVideo->TryOutstanding())
                return owed;
            std::unique_lock lock(mutex);
            never.wait_for(lock, std::chrono::milliseconds(2));
        }
        return std::nullopt;
    }

    gpu::LedgerClose CloseLedger(Clock::time_point deadline) override
    {
        gpu::LedgerClose close;
        if (!app.guestVideo)
            return close;
        app.closeNativeCompletion();
        close.ran = app.guestVideo->StopProducers(remaining(deadline));
        if (const auto ledger = app.guestVideo->Ledger())
        {
            const auto snapshot  = ledger->Snapshot();
            close.finalClosed    = snapshot.closedFinal;
            close.finalAbandoned = snapshot.finalAbandoned;
        }
        return close;
    }

    gpu::HookDepthReading HookDepths() override
    {
        gpu::HookDepthReading reading;
#if REREVVED_DEVELOPER
        const auto depths = gpu::guest_d3d::SnapshotHookDepths();
        reading.counted   = true;
        reading.total     = depths.total;
        reading.stable    = depths.stable;
#endif
        reading.deviceSectionParks = gpu::guest_d3d::DeviceSectionParks();
        return reading;
    }

private:
    static constexpr int kReceiptAttempts = 8;

    App& app;
};

void App::enableBoundedClose()
{
    namespace deadline = close_deadline;
    if (!EnableBoundedClose({ deadline::kTotalTimeout, deadline::kGuestStopTimeout, deadline::kWatchdogExitCode }))
    {
        REXLOG_ERROR("The bounded close could not be enabled; the close keeps its ordinary behavior");
        return;
    }
    boundedClose = true;
    closeApp.store(this, std::memory_order_release);
    deadline::Bind(&armCloseApp);
}

gpu::NativeCloseSequence& App::closeSequence()
{
    if (!nativeExit)
    {
        nativeExitHost = std::make_shared<CloseHost>(*this);
        nativeExit     = std::make_shared<gpu::NativeCloseSequence>(*nativeExitHost);
    }
    return *nativeExit;
}

// The callbacks run with or without native video services; the host answers "failed" without
// them, so the proof says unclean instead of the close skipping.
void App::OnBeforeGuestStop(std::chrono::steady_clock::time_point deadline)
{
    closeSequence().BeforeGuestStop(deadline);
}

void App::OnAfterGuestStop(const rex::system::GuestStopResult& result, std::chrono::steady_clock::time_point deadline)
{
    closeSequence().AfterGuestStop(result, deadline);
}

bool App::mayClosePresentation()
{
    return !boundedClose || closeSequence().MayClosePresentation();
}

void App::recordPresentationDrain(bool drained)
{
    if (boundedClose)
        closeSequence().RecordPresentationDrain(drained);
}

bool App::reportNativeExitProof()
{
    if (!boundedClose || exitProofReported)
        return false;
    exitProofReported = true;
    auto& sequence    = closeSequence();
    if (!guestVideo)
        sequence.NoteVideoAbsent();
    const auto& proof = sequence.Finish();
    // A close that kept the ledger still reports what it saw, from a snapshot that waits for nothing.
    if (guestVideo && proof.ledgerClose != gpu::Step::Done)
        guestVideo->LogLedgerNotClosed();
    try
    {
        REXLOG_INFO("{}", gpu::FormatExitProof(proof));
    }
    catch (...)
    {
    }
    // The census says its producers stopped only for a close the proof calls clean.
    return proof.Clean();
}

std::optional<gpu::OperationDeadline> App::sharedCloseDeadline() const
{
    if (const auto deadline = close_deadline())
        return gpu::OperationDeadline::At(*deadline - close_deadline::kProofReserve);
    return std::nullopt;
}

} // namespace rerevved
