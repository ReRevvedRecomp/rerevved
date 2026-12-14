#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/system/guest_stop.h>

#include "close_deadline.h"
#include "gpu/completion/completion_ledger.h"

namespace rerevved::gpu
{

inline constexpr std::chrono::milliseconds kPreStopDrainAllowance{ 2000 };
inline constexpr std::chrono::milliseconds kPostStopDrainAllowance{ 1000 };

struct HookDepthReading
{
    bool         counted = false;
    std::int64_t total   = 0;
    bool         stable  = false;
    // Device suspend or resume hooks that began and were not seen to release their deferral without
    // parking: a thread parked in one holds the device critical section. Read in every build.
    std::int64_t deviceSectionParks = 0;
};

enum class ProducerGate : std::uint8_t
{
    NotArmed, // no close was committed, so the producer was never asked to stop
    Timeout,
    Parked,
};

inline const char* ProducerGateName(ProducerGate gate) noexcept
{
    switch (gate)
    {
        case ProducerGate::Parked:
            return "parked";
        case ProducerGate::Timeout:
            return "timeout";
        case ProducerGate::NotArmed:
            break;
    }
    return "not_armed";
}

struct HostJoins
{
    bool completion = false;
    bool vblank     = false;
    bool flush      = false;
};

struct HeldImageRelease
{
    bool          ok           = false;
    std::uint64_t released     = 0;
    std::uint64_t failedWrites = 0;
};

enum class ReceiptWait : std::uint8_t
{
    Pending,
    ImagesOnly,
    Empty,
};

struct LedgerClose
{
    bool                   ran         = false;
    bool                   finalClosed = false;
    completion::DrainTally finalAbandoned;
};

class INativeCloseHost
{
public:
    using Clock = std::chrono::steady_clock;

    virtual ~INativeCloseHost() = default;

    virtual ProducerGate WaitProducerGate(Clock::time_point deadline) = 0;
    // With `imagesOnlyEnds` the wait also ends when only held images are owed, which a parked producer
    // cannot release; pass it only once no guest can admit work.
    virtual ReceiptWait WaitOutstanding(Clock::time_point deadline, bool imagesOnlyEnds) = 0;
    // Irreversible.
    virtual bool      FenceAdmission(Clock::time_point deadline) = 0;
    virtual HostJoins JoinWorkers(Clock::time_point deadline)    = 0;
    // Called only after the stop is proved, admission fenced and the workers joined, and before the receipt is read.
    virtual HeldImageRelease                             ReleaseHeldImages()                     = 0;
    virtual std::optional<completion::LedgerOutstanding> Outstanding()                           = 0;
    virtual LedgerClose                                  CloseLedger(Clock::time_point deadline) = 0;
    virtual HookDepthReading                             HookDepths()                            = 0;
};

enum class Step : std::uint8_t
{
    NotRun,
    Failed,
    Done,
};

inline Step StepOf(bool done) noexcept
{
    return done ? Step::Done : Step::Failed;
}

inline const char* StepName(Step step) noexcept
{
    switch (step)
    {
        case Step::Done:
            return "ok";
        case Step::Failed:
            return "failed";
        case Step::NotRun:
            break;
    }
    return "not_run";
}

// Clean is derived, never set.
struct NativeExitProof
{
    bool                                  preStopRan        = false;
    bool                                  preStopEmpty      = false; // a candidate: guests were still running
    bool                                  preStopImagesOnly = false;
    ProducerGate                          producerGate      = ProducerGate::NotArmed;
    bool                                  stopRecorded      = false;
    rex::system::GuestStopResult          stop;
    Step                                  hostFence          = Step::NotRun;
    Step                                  joinCompletion     = Step::NotRun;
    Step                                  joinVblank         = Step::NotRun;
    Step                                  joinFlush          = Step::NotRun;
    Step                                  imageRelease       = Step::NotRun;
    std::uint64_t                         imagesReleased     = 0;
    std::uint64_t                         imageWriteFailures = 0;
    bool                                  receiptRead        = false;
    std::optional<completion::DrainTally> receipt; // empty: unreadable
    std::string                           blocking;
    Step                                  ledgerClose = Step::NotRun;
    bool                                  finalClosed = false;
    completion::DrainTally                finalAbandoned;
    bool                                  finished = false;
    HookDepthReading                      depth;
    // Done only when it finished by the deadline; NotRun when the close kept them because the guests were not proved stopped.
    Step presentationDrain = Step::NotRun;
    bool videoAbsent       = false;

    // kStopped includes threads the SDK found blocked in a kernel wait outside any deferral: they
    // park if they ever wake, so they count as stopped (stop.blocked_count says how many).
    bool Stopped() const noexcept
    {
        return stopRecorded && stop.status == rex::system::GuestStopStatus::kStopped;
    }

    bool HostJoined() const noexcept
    {
        return hostFence == Step::Done && joinCompletion == Step::Done && joinVblank == Step::Done && joinFlush == Step::Done;
    }

    bool DepthsZero() const noexcept
    {
        return finished && depth.deviceSectionParks == 0 && (!depth.counted || (depth.stable && depth.total == 0));
    }

    // The final census may say its producers stopped only for this.
    bool ProducersStopped() const noexcept
    {
        return Stopped() && HostJoined() && DepthsZero();
    }

    bool Clean() const noexcept
    {
        return !videoAbsent && producerGate == ProducerGate::Parked && imageRelease == Step::Done && imageWriteFailures == 0 && presentationDrain == Step::Done && ProducersStopped() && receipt && receipt->empty() && blocking.empty() && ledgerClose == Step::Done && finalClosed &&
               finalAbandoned.empty();
    }

    std::vector<std::string> Reasons() const
    {
        std::vector<std::string> reasons;
        if (videoAbsent)
            reasons.emplace_back("guest_video_absent");
        // A producer that did not stop at a boundary can park later inside a frame, whose open work the
        // receipt does not show.
        if (producerGate != ProducerGate::Parked)
            reasons.emplace_back("producer_not_at_boundary");
        if (!stopRecorded)
            reasons.emplace_back("sdk_result_missing");
        else if (stop.status == rex::system::GuestStopStatus::kIncomplete)
            reasons.emplace_back("sdk_incomplete");
        else if (stop.status == rex::system::GuestStopStatus::kUnknown)
            reasons.emplace_back("sdk_unknown");
        else if (stop.exited_in_deferral_count != 0)
            reasons.emplace_back("exited_in_deferral");
        const auto step = [&](Step value, const char* name)
        {
            if (value != Step::Done)
                reasons.push_back(std::string(name) + (value == Step::Failed ? "_failed" : "_not_run"));
        };
        step(hostFence, "host_fence");
        step(joinCompletion, "join_completion");
        step(joinVblank, "join_vblank");
        step(joinFlush, "join_flush");
        step(imageRelease, "image_release");
        if (imageWriteFailures != 0)
            reasons.emplace_back("held_image_write_failed");
        if (finished && depth.deviceSectionParks != 0)
            reasons.emplace_back("device_section_parked");
        if (finished && depth.counted && !depth.stable)
            reasons.emplace_back("hook_depth_unstable");
        else if (finished && depth.counted && depth.total != 0)
            reasons.emplace_back("hook_depth_nonzero");
        if (!receiptRead)
            reasons.emplace_back("receipt_not_read");
        else if (!receipt)
            reasons.emplace_back("receipt_unknown");
        else if (!receipt->empty())
            reasons.emplace_back("receipt_nonzero");
        else if (!blocking.empty())
            reasons.emplace_back("receipt_blocking");
        step(ledgerClose, "ledger_close");
        step(presentationDrain, "presentation_drain");
        if (ledgerClose == Step::Done && !finalClosed)
            reasons.emplace_back("final_not_closed");
        if (ledgerClose == Step::Done && !finalAbandoned.empty())
            reasons.emplace_back("final_abandoned_nonzero");
        return reasons;
    }
};

inline std::string FormatTally(const completion::DrainTally& tally)
{
    return std::format("{}/{}/{}/{}/{}/{}", tally.spans, tally.callbacks, tally.resolves, tally.held, tally.replays, tally.images);
}

inline const char* GuestStopStatusName(rex::system::GuestStopStatus status) noexcept
{
    switch (status)
    {
        case rex::system::GuestStopStatus::kStopped:
            return "stopped";
        case rex::system::GuestStopStatus::kIncomplete:
            return "incomplete";
        case rex::system::GuestStopStatus::kUnknown:
            break;
    }
    return "unknown";
}

inline std::string Token(std::string_view text)
{
    std::string name(text);
    for (auto& character : name)
    {
        const bool plain = (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
                           (character >= 'a' && character <= 'z') || character == '_' || character == '-' || character == '.';
        if (!plain)
            character = '_';
    }
    return name;
}

inline std::string FormatThreadName(const rex::system::GuestStopStraggler& thread)
{
    if (!thread.name_known || thread.name.empty())
        return "unnamed";
    return Token(thread.name);
}

inline std::string FormatExitProof(const NativeExitProof& proof)
{
    std::string stragglers;
    for (const auto& thread : proof.stop.stragglers)
    {
        if (!stragglers.empty())
            stragglers += ',';
        stragglers += std::format("{}:{}", thread.thread_id, FormatThreadName(thread));
        if (thread.in_deferral)
            stragglers += ":in_deferral";
        if (thread.exiting)
            stragglers += ":exiting";
        if (thread.blocked)
            stragglers += ":blocked";
    }
    if (stragglers.empty())
        stragglers = "none";
    std::string reasons;
    for (const auto& reason : proof.Reasons())
    {
        if (!reasons.empty())
            reasons += ',';
        reasons += reason;
    }
    if (reasons.empty())
        reasons = "none";
    const std::string depth = proof.finished && proof.depth.counted
                                  ? std::format("hook_depth_total={} hook_depth_stable={}", proof.depth.total, proof.depth.stable ? 1 : 0)
                                  : std::string("hook_depth_total=n/a hook_depth_stable=n/a");
    return std::format(
        "Native exit proof: result={} sdk_status={} parked={} exited={} unstarted={} exited_in_deferral={} created_after_stop={} "
        "stragglers={} straggler_threads={} host_fence={} join_completion={} join_vblank={} join_flush={} {} device_section_parks={} "
        "ledger_close={} "
        "presentation_drain={} final_closed={} pre_stop_empty={} outstanding={} blocking={} blocked={} producer_gate={} held_images_released={} held_image_failures={} pre_stop_images_only={} reasons={}",
        proof.Clean() ? "clean" : "unclean",
        proof.stopRecorded ? GuestStopStatusName(proof.stop.status) : "missing",
        proof.stop.parked_count,
        proof.stop.exited_count,
        proof.stop.unstarted_count,
        proof.stop.exited_in_deferral_count,
        proof.stop.created_after_stop_count,
        proof.stop.stragglers.size(),
        stragglers,
        StepName(proof.hostFence),
        StepName(proof.joinCompletion),
        StepName(proof.joinVblank),
        StepName(proof.joinFlush),
        depth,
        proof.finished ? std::to_string(proof.depth.deviceSectionParks) : std::string("n/a"),
        StepName(proof.ledgerClose),
        StepName(proof.presentationDrain),
        proof.finalClosed ? 1 : 0,
        proof.preStopRan ? (proof.preStopEmpty ? "1" : "0") : "n/a",
        proof.receipt ? FormatTally(*proof.receipt) : std::string("unknown"),
        proof.blocking.empty() ? std::string("none") : Token(proof.blocking),
        proof.stop.blocked_count,
        ProducerGateName(proof.producerGate),
        proof.imageRelease == Step::NotRun ? std::string("n/a") : std::to_string(proof.imagesReleased),
        proof.imageRelease == Step::NotRun ? std::string("n/a") : std::to_string(proof.imageWriteFailures),
        proof.preStopRan ? (proof.preStopImagesOnly ? "1" : "0") : "n/a",
        reasons);
}

// Pre-stop: the producer stops at a frame boundary while consumers still run, so an empty receipt
// is only a candidate. After-stop: fence admission, join the workers, recheck the receipt, then
// close the ledger; a failure leaves every owner in place for the hard exit.
class NativeCloseSequence
{
public:
    using Clock = std::chrono::steady_clock;

    explicit NativeCloseSequence(INativeCloseHost& host, std::function<Clock::time_point()> now = []
                                                         {
                                                             return Clock::now();
                                                         })
    : host(host)
    , now(std::move(now))
    {
    }

    void BeforeGuestStop(Clock::time_point deadline)
    {
        if (proof_.preStopRan)
            return;
        proof_.preStopRan        = true;
        const auto limit         = Limit(deadline, kPreStopDrainAllowance);
        proof_.producerGate      = host.WaitProducerGate(limit);
        const auto wait          = host.WaitOutstanding(limit, proof_.producerGate == ProducerGate::Parked);
        proof_.preStopEmpty      = wait == ReceiptWait::Empty;
        proof_.preStopImagesOnly = wait == ReceiptWait::ImagesOnly;
    }

    void AfterGuestStop(const rex::system::GuestStopResult& result, Clock::time_point deadline)
    {
        if (proof_.stopRecorded)
            return;
        proof_.stop         = result;
        proof_.stopRecorded = true;
        if (result.status != rex::system::GuestStopStatus::kStopped)
            return;
        (void)host.WaitOutstanding(Limit(deadline, kPostStopDrainAllowance), true);
        const auto usable = Usable(deadline);
        proof_.hostFence  = StepOf(host.FenceAdmission(usable));
        if (proof_.hostFence != Step::Done)
            return;
        const HostJoins joins = host.JoinWorkers(usable);
        proof_.joinCompletion = StepOf(joins.completion);
        proof_.joinVblank     = StepOf(joins.vblank);
        proof_.joinFlush      = StepOf(joins.flush);
        if (!proof_.HostJoined())
            return;
        const HeldImageRelease released = host.ReleaseHeldImages();
        proof_.imageRelease             = StepOf(released.ok);
        proof_.imagesReleased           = released.released;
        proof_.imageWriteFailures       = released.failedWrites;
        proof_.receiptRead              = true;
        if (const auto owed = host.Outstanding())
        {
            proof_.receipt  = owed->tally;
            proof_.blocking = owed->blocking;
        }
        const LedgerClose close = host.CloseLedger(usable);
        proof_.ledgerClose      = StepOf(close.ran);
        proof_.finalClosed      = close.ran && close.finalClosed;
        proof_.finalAbandoned   = close.finalAbandoned;
    }

    // Closing the presentation stream and producer needs the guests proved stopped and the host
    // workers joined: a straggler may still submit to them.
    bool MayClosePresentation() const noexcept
    {
        return proof_.Stopped() && proof_.HostJoined();
    }

    void RecordPresentationDrain(bool drained) noexcept
    {
        proof_.presentationDrain = StepOf(drained);
    }

    void NoteVideoAbsent() noexcept
    {
        proof_.videoAbsent = true;
    }

    const NativeExitProof& Finish()
    {
        if (!proof_.finished)
        {
            proof_.depth    = host.HookDepths();
            proof_.finished = true;
        }
        return proof_;
    }

    const NativeExitProof& Proof() const noexcept
    {
        return proof_;
    }

private:
    Clock::time_point Usable(Clock::time_point deadline) const
    {
        return deadline - close_deadline::kProofReserve;
    }

    Clock::time_point Limit(Clock::time_point deadline, std::chrono::milliseconds allowance) const
    {
        return std::min(Usable(deadline), now() + allowance);
    }

    INativeCloseHost&                  host;
    std::function<Clock::time_point()> now;
    NativeExitProof                    proof_;
};

} // namespace rerevved::gpu
