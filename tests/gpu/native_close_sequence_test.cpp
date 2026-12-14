#include "gpu/present/native_close_sequence.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

using namespace rerevved::gpu;
using rex::system::GuestStopResult;
using rex::system::GuestStopStatus;

namespace
{

using Clock = std::chrono::steady_clock;

// Records the calls in order and answers from its fields.
class FakeHost : public INativeCloseHost
{
public:
    std::vector<std::string>                     calls;
    std::vector<Clock::duration>                 waitLimits;
    std::vector<Clock::duration>                 gateLimits;
    ProducerGate                                 gate             = ProducerGate::Parked;
    bool                                         emptyAnswer      = true;
    bool                                         imagesOnlyAnswer = false;
    std::vector<bool>                            imagesOnlyAllowed;
    bool                                         fenced = true;
    HostJoins                                    joins{ true, true, true };
    HeldImageRelease                             released{ true, 0 };
    std::optional<completion::LedgerOutstanding> receipt = completion::LedgerOutstanding{};
    LedgerClose                                  ledger{ true, true, {} };
    HookDepthReading                             depth{ true, 0, true };
    Clock::time_point                            base = Clock::time_point{} + std::chrono::hours(1);

    ProducerGate WaitProducerGate(Clock::time_point deadline) override
    {
        calls.emplace_back("gate");
        gateLimits.push_back(deadline - base);
        return gate;
    }

    ReceiptWait WaitOutstanding(Clock::time_point deadline, bool imagesOnlyEnds) override
    {
        calls.emplace_back("wait");
        waitLimits.push_back(deadline - base);
        imagesOnlyAllowed.push_back(imagesOnlyEnds);
        if (emptyAnswer)
            return ReceiptWait::Empty;
        return imagesOnlyAnswer && imagesOnlyEnds ? ReceiptWait::ImagesOnly : ReceiptWait::Pending;
    }

    bool FenceAdmission(Clock::time_point) override
    {
        calls.emplace_back("fence");
        return fenced;
    }

    HostJoins JoinWorkers(Clock::time_point) override
    {
        calls.emplace_back("join");
        return joins;
    }

    HeldImageRelease ReleaseHeldImages() override
    {
        calls.emplace_back("release");
        return released;
    }

    std::optional<completion::LedgerOutstanding> Outstanding() override
    {
        calls.emplace_back("receipt");
        return receipt;
    }

    LedgerClose CloseLedger(Clock::time_point) override
    {
        calls.emplace_back("ledger");
        return ledger;
    }

    HookDepthReading HookDepths() override
    {
        calls.emplace_back("depths");
        return depth;
    }
};

GuestStopResult stopped()
{
    GuestStopResult result;
    result.status       = GuestStopStatus::kStopped;
    result.parked_count = 3;
    return result;
}

// The injected clock stays at `base`, so every limit is a fixed offset from it.
struct Fixture
{
    FakeHost            host;
    NativeCloseSequence sequence{ host, [this]
                                  {
                                      return host.base;
                                  } };
    Clock::time_point deadline = host.base + std::chrono::seconds(10);
};

bool hasReason(const NativeExitProof& proof, const std::string& reason)
{
    const auto reasons = proof.Reasons();
    return std::find(reasons.begin(), reasons.end(), reason) != reasons.end();
}

using Calls = std::vector<std::string>;

} // namespace

TEST_CASE("pre-stop waits for the receipt and closes nothing", "[ctest][native-close]")
{
    Fixture f;
    f.sequence.BeforeGuestStop(f.deadline);
    REQUIRE(f.host.calls == Calls{ "gate", "wait" });
    REQUIRE(f.sequence.Proof().preStopRan);
    REQUIRE(f.sequence.Proof().preStopEmpty);
    // An empty receipt while guests run is a candidate, not a proof.
    REQUIRE_FALSE(f.sequence.Proof().Clean());
    REQUIRE_FALSE(f.sequence.Proof().ProducersStopped());
}

TEST_CASE("pre-stop wait is bounded by its allowance and the deadline", "[ctest][native-close]")
{
    Fixture f;
    f.sequence.BeforeGuestStop(f.deadline);
    REQUIRE(f.host.waitLimits.at(0) == kPreStopDrainAllowance);
    REQUIRE(f.host.gateLimits.at(0) == kPreStopDrainAllowance);

    // The limit keeps the proof reserve: a deadline reserve + 300 ms away leaves 300 ms.
    const auto reserve = rerevved::close_deadline::kProofReserve;
    Fixture    soon;
    soon.sequence.BeforeGuestStop(soon.host.base + reserve + std::chrono::milliseconds(300));
    REQUIRE(soon.host.waitLimits.at(0) == std::chrono::milliseconds(300));
    REQUIRE(soon.host.gateLimits.at(0) == std::chrono::milliseconds(300));

    // A deadline inside the reserve gives a limit already past; the host treats that as "do not
    // wait" (one check, then Timeout or a pending receipt).
    Fixture late;
    late.sequence.BeforeGuestStop(late.host.base + std::chrono::milliseconds(300));
    REQUIRE(late.host.waitLimits.at(0) == std::chrono::milliseconds(300) - reserve);
    REQUIRE(late.host.gateLimits.at(0) == std::chrono::milliseconds(300) - reserve);
}

TEST_CASE("post-stop fences, joins, rechecks the receipt, then closes the ledger", "[ctest][native-close]")
{
    Fixture f;
    f.sequence.BeforeGuestStop(f.deadline);
    f.host.calls.clear();
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.Finish();
    REQUIRE(f.host.calls == Calls{ "wait", "fence", "join", "release", "receipt", "ledger", "depths" });
    REQUIRE(f.sequence.Proof().producerGate == ProducerGate::Parked);
    // The presentation drain at the hard exit is the last thing the proof waits for.
    REQUIRE_FALSE(f.sequence.Proof().Clean());
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Proof();
    REQUIRE(proof.Clean());
    REQUIRE(proof.ProducersStopped());
    REQUIRE(FormatExitProof(proof).find("result=clean") != std::string::npos);
}

TEST_CASE("kIncomplete tears nothing down and is unclean", "[ctest][native-close]")
{
    Fixture         f;
    GuestStopResult result = stopped();
    result.status          = GuestStopStatus::kIncomplete;
    result.stragglers.push_back({ 7, "Main", true, true, false });
    f.sequence.AfterGuestStop(result, f.deadline);
    f.sequence.Finish();
    REQUIRE(f.host.calls == Calls{ "depths" });
    const auto& proof = f.sequence.Proof();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE_FALSE(proof.ProducersStopped());
    REQUIRE(hasReason(proof, "sdk_incomplete"));
    const auto line = FormatExitProof(proof);
    REQUIRE(line.find("result=unclean") != std::string::npos);
    REQUIRE(line.find("7:Main:in_deferral") != std::string::npos);
}

TEST_CASE("a failed fence stops the close before any join", "[ctest][native-close]")
{
    Fixture f;
    f.host.fenced = false;
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.Finish();
    REQUIRE(f.host.calls == Calls{ "wait", "fence", "depths" });
    REQUIRE_FALSE(f.sequence.Proof().ProducersStopped());
    REQUIRE(hasReason(f.sequence.Proof(), "host_fence_failed"));
}

TEST_CASE("a failed join keeps the ledger open and is unclean", "[ctest][native-close]")
{
    for (int which = 0; which < 3; ++which)
    {
        Fixture f;
        f.host.joins = { which != 0, which != 1, which != 2 };
        f.sequence.AfterGuestStop(stopped(), f.deadline);
        f.sequence.Finish();
        REQUIRE(f.host.calls == Calls{ "wait", "fence", "join", "depths" });
        REQUIRE_FALSE(f.sequence.Proof().Clean());
        REQUIRE_FALSE(f.sequence.Proof().ProducersStopped());
    }
}

TEST_CASE("a nonzero or unreadable receipt is unclean", "[ctest][native-close]")
{
    Fixture                       owed;
    completion::LedgerOutstanding outstanding;
    outstanding.tally.callbacks = 2;
    outstanding.blocking        = "callback 0x826A3FB8";
    owed.host.receipt           = outstanding;
    owed.sequence.AfterGuestStop(stopped(), owed.deadline);
    owed.sequence.Finish();
    REQUIRE_FALSE(owed.sequence.Proof().Clean());
    REQUIRE(hasReason(owed.sequence.Proof(), "receipt_nonzero"));
    // The producers did stop; the owed work is what makes it unclean.
    REQUIRE(owed.sequence.Proof().ProducersStopped());
    REQUIRE(FormatExitProof(owed.sequence.Proof()).find("outstanding=0/2/0/0/0/0") != std::string::npos);

    Fixture unknown;
    unknown.host.receipt = std::nullopt;
    unknown.sequence.AfterGuestStop(stopped(), unknown.deadline);
    unknown.sequence.Finish();
    REQUIRE_FALSE(unknown.sequence.Proof().Clean());
    REQUIRE(hasReason(unknown.sequence.Proof(), "receipt_unknown"));
}

TEST_CASE("the proof needs the hook depths to be zero and stable", "[ctest][native-close]")
{
    Fixture f;
    f.host.depth = { true, 2, true };
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.Finish();
    REQUIRE_FALSE(f.sequence.Proof().ProducersStopped());
    REQUIRE(hasReason(f.sequence.Proof(), "hook_depth_nonzero"));

    Fixture unstable;
    unstable.host.depth = { true, 0, false };
    unstable.sequence.AfterGuestStop(stopped(), unstable.deadline);
    unstable.sequence.Finish();
    REQUIRE_FALSE(unstable.sequence.Proof().ProducersStopped());
}

TEST_CASE("a close whose callbacks never ran is unclean", "[ctest][native-close]")
{
    Fixture     f;
    const auto& proof = f.sequence.Finish();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE_FALSE(proof.ProducersStopped());
    REQUIRE(hasReason(proof, "sdk_result_missing"));
    REQUIRE(FormatExitProof(proof).find("sdk_status=missing") != std::string::npos);
}

TEST_CASE("a failed or missing presentation drain is unclean and says so", "[ctest][native-close]")
{
    Fixture failed;
    failed.sequence.AfterGuestStop(stopped(), failed.deadline);
    failed.sequence.RecordPresentationDrain(false);
    const auto& proof = failed.sequence.Finish();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE(proof.ProducersStopped());
    REQUIRE(hasReason(proof, "presentation_drain_failed"));
    REQUIRE(FormatExitProof(proof).find(" presentation_drain=failed ") != std::string::npos);

    Fixture notRun;
    notRun.sequence.AfterGuestStop(stopped(), notRun.deadline);
    const auto& kept = notRun.sequence.Finish();
    REQUIRE_FALSE(kept.Clean());
    REQUIRE(hasReason(kept, "presentation_drain_not_run"));
    REQUIRE(FormatExitProof(kept).find(" presentation_drain=not_run ") != std::string::npos);
}

TEST_CASE("the presentation is closed only after the guests are proved stopped and joined", "[ctest][native-close]")
{
    Fixture clean;
    clean.sequence.AfterGuestStop(stopped(), clean.deadline);
    REQUIRE(clean.sequence.MayClosePresentation());

    Fixture         incomplete;
    GuestStopResult result = stopped();
    result.status          = GuestStopStatus::kIncomplete;
    incomplete.sequence.AfterGuestStop(result, incomplete.deadline);
    REQUIRE_FALSE(incomplete.sequence.MayClosePresentation());

    Fixture fence;
    fence.host.fenced = false;
    fence.sequence.AfterGuestStop(stopped(), fence.deadline);
    REQUIRE_FALSE(fence.sequence.MayClosePresentation());

    Fixture join;
    join.host.joins = { true, false, true };
    join.sequence.AfterGuestStop(stopped(), join.deadline);
    REQUIRE_FALSE(join.sequence.MayClosePresentation());

    Fixture never;
    REQUIRE_FALSE(never.sequence.MayClosePresentation());
}

TEST_CASE("a start that left no video services is unclean with its reason", "[ctest][native-close]")
{
    Fixture f;
    f.host.fenced  = false;
    f.host.joins   = {};
    f.host.receipt = std::nullopt;
    f.sequence.NoteVideoAbsent();
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    const auto& proof = f.sequence.Finish();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE(hasReason(proof, "guest_video_absent"));
    REQUIRE(FormatExitProof(proof).find("result=unclean") != std::string::npos);
}

TEST_CASE("a guest parked in a device section hook makes the proof unclean", "[ctest][native-close]")
{
    Fixture f;
    f.host.depth = { true, 0, true, 1 };
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Finish();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE_FALSE(proof.ProducersStopped());
    REQUIRE(hasReason(proof, "device_section_parked"));
    REQUIRE(FormatExitProof(proof).find(" device_section_parks=1 ") != std::string::npos);

    Fixture none;
    none.sequence.AfterGuestStop(stopped(), none.deadline);
    none.sequence.RecordPresentationDrain(true);
    REQUIRE(FormatExitProof(none.sequence.Finish()).find(" device_section_parks=0 ") != std::string::npos);
}

TEST_CASE("no phase may wait into the tail kept for the proof", "[ctest][native-close]")
{
    // The host records the limit each phase was given; none passes deadline - reserve.
    struct LimitHost final : FakeHost
    {
        std::vector<Clock::time_point> limits;

        bool FenceAdmission(Clock::time_point limit) override
        {
            limits.push_back(limit);
            return FakeHost::FenceAdmission(limit);
        }

        HostJoins JoinWorkers(Clock::time_point limit) override
        {
            limits.push_back(limit);
            return FakeHost::JoinWorkers(limit);
        }

        LedgerClose CloseLedger(Clock::time_point limit) override
        {
            limits.push_back(limit);
            return FakeHost::CloseLedger(limit);
        }
    };

    LimitHost           host;
    const auto          reserve = rerevved::close_deadline::kProofReserve;
    NativeCloseSequence sequence(host, [&]
                                 {
                                     return host.base;
                                 });
    const auto          deadline = host.base + std::chrono::seconds(10);
    sequence.BeforeGuestStop(deadline);
    sequence.AfterGuestStop(stopped(), deadline);
    REQUIRE(host.limits.size() == 3);
    for (const auto limit : host.limits)
        REQUIRE(limit == deadline - reserve);
    for (const auto wait : host.waitLimits)
        REQUIRE(wait <= (deadline - reserve) - host.base);
    for (const auto wait : host.gateLimits)
        REQUIRE(wait <= (deadline - reserve) - host.base);

    // A deadline already inside the tail leaves every wait with nothing: the phases fail and the
    // sequence still reaches the proof.
    LimitHost           late;
    NativeCloseSequence lateSequence(late, [&]
                                     {
                                         return late.base;
                                     });
    const auto          tight = late.base + std::chrono::seconds(1);
    lateSequence.BeforeGuestStop(tight);
    REQUIRE(late.waitLimits.at(0) < std::chrono::milliseconds(0));
    lateSequence.AfterGuestStop(stopped(), tight);
    REQUIRE(late.limits.at(0) < late.base);
    REQUIRE_FALSE(lateSequence.Finish().Clean());
}

TEST_CASE("each callback acts once", "[ctest][native-close]")
{
    Fixture f;
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    const auto count = f.host.calls.size();
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    REQUIRE(f.host.calls.size() == count);
    REQUIRE(std::count(f.host.calls.begin(), f.host.calls.end(), "fence") == 1);
}

TEST_CASE("proof line is one ASCII line with the fixed prefix and fields", "[ctest][native-close]")
{
    Fixture f;
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto line = FormatExitProof(f.sequence.Finish());
    REQUIRE(line.rfind("Native exit proof: result=clean sdk_status=stopped parked=3 ", 0) == 0);
    REQUIRE(line.find('\n') == std::string::npos);
    for (const unsigned char c : line)
        REQUIRE((c >= 0x20 && c < 0x7F));
    REQUIRE(line.find(" hook_depth_total=0 hook_depth_stable=1 ") != std::string::npos);
    REQUIRE(line.find(" pre_stop_empty=1 ") != std::string::npos);
    REQUIRE(line.find(" blocked=0 producer_gate=parked held_images_released=0 held_image_failures=0 pre_stop_images_only=0 reasons=none") != std::string::npos);
    REQUIRE(line.substr(line.size() - 12) == "reasons=none");
}

TEST_CASE("the producer gate result is recorded and printed", "[ctest][native-close]")
{
    const std::pair<ProducerGate, const char*> cases[] = {
        { ProducerGate::Parked, " producer_gate=parked " },
        { ProducerGate::Timeout, " producer_gate=timeout " },
        { ProducerGate::NotArmed, " producer_gate=not_armed " },
    };
    for (const auto& [gate, text] : cases)
    {
        Fixture f;
        f.host.gate = gate;
        f.sequence.BeforeGuestStop(f.deadline);
        f.sequence.AfterGuestStop(stopped(), f.deadline);
        const auto& proof = f.sequence.Finish();
        REQUIRE(proof.producerGate == gate);
        REQUIRE(FormatExitProof(proof).find(text) != std::string::npos);
        // The SDK stop and the receipt decide the producers; only a parked producer can be clean.
        REQUIRE(proof.ProducersStopped());
        f.sequence.RecordPresentationDrain(true);
        REQUIRE(proof.Clean() == (gate == ProducerGate::Parked));
        REQUIRE(hasReason(proof, "producer_not_at_boundary") == (gate != ProducerGate::Parked));
    }
    // Without a pre-stop callback nothing armed the gate.
    Fixture never;
    never.sequence.AfterGuestStop(stopped(), never.deadline);
    REQUIRE(FormatExitProof(never.sequence.Finish()).find(" producer_gate=not_armed ") != std::string::npos);
}

TEST_CASE("the pre-stop wait asks the gate before the receipt", "[ctest][native-close]")
{
    Fixture f;
    f.host.gate        = ProducerGate::Timeout;
    f.host.emptyAnswer = true;
    f.sequence.BeforeGuestStop(f.deadline);
    // A producer that never reached a boundary still lets the receipt be read, and the close goes on.
    REQUIRE(f.host.calls == Calls{ "gate", "wait" });
    REQUIRE(f.sequence.Proof().preStopEmpty);
    REQUIRE(f.sequence.Proof().producerGate == ProducerGate::Timeout);
}

TEST_CASE("threads the SDK found blocked count as stopped", "[ctest][native-close]")
{
    Fixture         f;
    GuestStopResult result = stopped();
    result.blocked_count   = 4;
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(result, f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Finish();
    REQUIRE(proof.Stopped());
    REQUIRE(proof.ProducersStopped());
    REQUIRE(proof.Clean());
    const auto line = FormatExitProof(proof);
    REQUIRE(line.find(" blocked=4 ") != std::string::npos);
    // The new fields come before the reasons, after every older field.
    REQUIRE(line.find(" blocking=none blocked=4 producer_gate=parked held_images_released=0 held_image_failures=0 pre_stop_images_only=0 reasons=none") != std::string::npos);
}

TEST_CASE("a blocked straggler is marked and keeps the close unclean", "[ctest][native-close]")
{
    Fixture         f;
    GuestStopResult result = stopped();
    result.status          = GuestStopStatus::kIncomplete;
    rex::system::GuestStopStraggler held;
    held.thread_id   = 6;
    held.name        = "Main";
    held.name_known  = true;
    held.in_deferral = true;
    held.blocked     = true;
    result.stragglers.push_back(held);
    f.sequence.AfterGuestStop(result, f.deadline);
    const auto& proof = f.sequence.Finish();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE_FALSE(proof.ProducersStopped());
    REQUIRE(FormatExitProof(proof).find("6:Main:in_deferral:blocked") != std::string::npos);
}

TEST_CASE("thread names in the proof line are one token", "[ctest][native-close]")
{
    const rex::system::GuestStopStraggler named{ 9, "GPU Worker (x)", true, false, true };
    REQUIRE(FormatThreadName(named) == "GPU_Worker__x_");
    const rex::system::GuestStopStraggler unnamed{ 9, "", false, false, false };
    REQUIRE(FormatThreadName(unnamed) == "unnamed");
}

TEST_CASE("a close without a parked producer is never clean", "[ctest][native-close]")
{
    // The producer can park mid-frame after a gate timeout, with its open frame missing from the
    // receipt; everything else proved is not enough.
    for (const auto gate : { ProducerGate::Timeout, ProducerGate::NotArmed })
    {
        Fixture f;
        f.host.gate = gate;
        f.sequence.BeforeGuestStop(f.deadline);
        f.sequence.AfterGuestStop(stopped(), f.deadline);
        f.sequence.RecordPresentationDrain(true);
        const auto& proof = f.sequence.Finish();
        REQUIRE_FALSE(proof.Clean());
        REQUIRE(hasReason(proof, "producer_not_at_boundary"));
        const auto line = FormatExitProof(proof);
        REQUIRE(line.find("result=unclean") != std::string::npos);
        REQUIRE(line.find("producer_not_at_boundary") != std::string::npos);
    }
}

TEST_CASE("held images are released after the joins and before the receipt is read", "[ctest][native-close]")
{
    Fixture f;
    f.host.released = { true, 25 };
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Finish();
    const auto  fence = std::find(f.host.calls.begin(), f.host.calls.end(), "fence");
    const auto  join  = std::find(f.host.calls.begin(), f.host.calls.end(), "join");
    const auto  rel   = std::find(f.host.calls.begin(), f.host.calls.end(), "release");
    const auto  rcpt  = std::find(f.host.calls.begin(), f.host.calls.end(), "receipt");
    REQUIRE((fence < join && join < rel && rel < rcpt));
    REQUIRE(proof.imageRelease == Step::Done);
    REQUIRE(proof.imagesReleased == 25);
    REQUIRE(proof.Clean());
    REQUIRE(FormatExitProof(proof).find(" held_images_released=25 held_image_failures=0 pre_stop_images_only=0 reasons=none") != std::string::npos);
}

TEST_CASE("held images are released only once the stop, fence and joins are proved", "[ctest][native-close]")
{
    Fixture         incomplete;
    GuestStopResult result = stopped();
    result.status          = GuestStopStatus::kIncomplete;
    incomplete.sequence.AfterGuestStop(result, incomplete.deadline);
    REQUIRE(std::count(incomplete.host.calls.begin(), incomplete.host.calls.end(), "release") == 0);
    REQUIRE(FormatExitProof(incomplete.sequence.Finish()).find(" held_images_released=n/a ") != std::string::npos);

    Fixture fence;
    fence.host.fenced = false;
    fence.sequence.AfterGuestStop(stopped(), fence.deadline);
    REQUIRE(std::count(fence.host.calls.begin(), fence.host.calls.end(), "release") == 0);

    Fixture join;
    join.host.joins = { true, true, false };
    join.sequence.AfterGuestStop(stopped(), join.deadline);
    REQUIRE(std::count(join.host.calls.begin(), join.host.calls.end(), "release") == 0);
}

TEST_CASE("a hold that could not be released keeps the close unclean and the receipt is still read", "[ctest][native-close]")
{
    Fixture f;
    f.host.released = { false, 3 };
    completion::LedgerOutstanding owed;
    owed.tally.images = 4;
    owed.blocking     = "held image";
    f.host.receipt    = owed;
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Finish();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE(hasReason(proof, "image_release_failed"));
    // Images still owed after the release are shown, never hidden.
    REQUIRE(hasReason(proof, "receipt_nonzero"));
    REQUIRE(FormatExitProof(proof).find("outstanding=0/0/0/0/0/4") != std::string::npos);
    REQUIRE(std::count(f.host.calls.begin(), f.host.calls.end(), "receipt") == 1);
}

TEST_CASE("images owed after a release stay blocking and unclean", "[ctest][native-close]")
{
    // Untracked holds (a bookkeeping failure) are not released and stay in the receipt.
    Fixture f;
    f.host.released = { true, 20 };
    completion::LedgerOutstanding owed;
    owed.tally.images = 5;
    owed.blocking     = "held image";
    f.host.receipt    = owed;
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Finish();
    REQUIRE_FALSE(proof.Clean());
    REQUIRE(hasReason(proof, "receipt_nonzero"));
    REQUIRE(proof.ProducersStopped());
}

TEST_CASE("a failed release is unclean even with an empty receipt", "[ctest][native-close]")
{
    Fixture f;
    f.host.released = { false, 3 };
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Finish();
    REQUIRE(proof.receipt);
    REQUIRE(proof.receipt->empty());
    REQUIRE_FALSE(proof.Clean());
    REQUIRE(hasReason(proof, "image_release_failed"));
    REQUIRE(FormatExitProof(proof).find("result=unclean") != std::string::npos);
}

TEST_CASE("a held image that failed for a guest read keeps the close unclean", "[ctest][native-close]")
{
    Fixture f;
    f.host.released = { true, 2, 1 };
    f.sequence.BeforeGuestStop(f.deadline);
    f.sequence.AfterGuestStop(stopped(), f.deadline);
    f.sequence.RecordPresentationDrain(true);
    const auto& proof = f.sequence.Finish();
    REQUIRE(proof.receipt->empty());
    REQUIRE(proof.ProducersStopped());
    REQUIRE_FALSE(proof.Clean());
    REQUIRE(hasReason(proof, "held_image_write_failed"));
    REQUIRE(FormatExitProof(proof).find(" held_images_released=2 held_image_failures=1 ") != std::string::npos);
}

TEST_CASE("an images-only receipt ends the pre-stop wait only for a parked producer", "[ctest][native-close]")
{
    Fixture parked;
    parked.host.emptyAnswer      = false;
    parked.host.imagesOnlyAnswer = true;
    parked.sequence.BeforeGuestStop(parked.deadline);
    REQUIRE(parked.host.imagesOnlyAllowed == std::vector<bool>{ true });
    REQUIRE_FALSE(parked.sequence.Proof().preStopEmpty);
    REQUIRE(parked.sequence.Proof().preStopImagesOnly);
    parked.sequence.AfterGuestStop(stopped(), parked.deadline);
    parked.sequence.RecordPresentationDrain(true);
    const auto line = FormatExitProof(parked.sequence.Finish());
    REQUIRE(line.find(" pre_stop_empty=0 ") != std::string::npos);
    REQUIRE(line.find(" pre_stop_images_only=1 reasons=none") != std::string::npos);
    // The post-stop wait runs with every guest stopped, so it may end on images alone.
    REQUIRE(parked.host.imagesOnlyAllowed == std::vector<bool>{ true, true });

    for (const auto gate : { ProducerGate::Timeout, ProducerGate::NotArmed })
    {
        Fixture running;
        running.host.gate             = gate;
        running.host.emptyAnswer      = false;
        running.host.imagesOnlyAnswer = true;
        running.sequence.BeforeGuestStop(running.deadline);
        REQUIRE(running.host.imagesOnlyAllowed == std::vector<bool>{ false });
        REQUIRE_FALSE(running.sequence.Proof().preStopEmpty);
        REQUIRE_FALSE(running.sequence.Proof().preStopImagesOnly);
    }
}
