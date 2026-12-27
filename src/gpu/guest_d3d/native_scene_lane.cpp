#include "native_scene_lane.h"

#include "gpu/completion/completion_ledger.h"
#include "indexed_buffer_consume.h"
#include "lean_hooks.h"
#include "native_draw_dispatch.h"
#include "native_draw_families.h"
#include "native_draw_hit.h"
#include "native_frame_assembler.h"
#include "shadow_race_probe.h"

#include <rex/logging.h>
#include <rex/ppc/context.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <functional>
#include <thread>

namespace rerevved::gpu::guest_d3d
{

std::atomic<bool> sceneLaneEnabled{ false };

namespace
{

// Kept until the counts reset, so the final line still names it.
std::atomic<bool> sceneLaneRenewSeen{ false };

constexpr std::uint8_t    kLedgerModeStats = 1, kLedgerModeRuns = 2;
std::atomic<std::uint8_t> laneLedgerMode{ 0 };

void SetLedgerMode(std::uint8_t bit, bool on) noexcept
{
    if (on)
        laneLedgerMode.fetch_or(bit, std::memory_order_relaxed);
    else
        laneLedgerMode.fetch_and(static_cast<std::uint8_t>(~bit), std::memory_order_relaxed);
}

thread_local std::optional<completion::CompletionLedger::DrawRun> laneDrawRun;

// A thread's open run from an earlier generation is dropped, not counted.
std::atomic<std::uint64_t>  runStatsGeneration{ 1 };
thread_local DrawRunTracker runTracker;

DrawRunTracker& BoundRunTracker(const void* ledger) noexcept
{
    runTracker.Rebind(ledger, runStatsGeneration.load(std::memory_order_relaxed));
    return runTracker;
}

} // namespace

namespace
{

struct Totals
{
    LeanCounter                                       tried, taken, consumed, refused, tailDropped, samples, totalNanoseconds;
    std::array<LeanCounter, kSceneLaneReasonCount>    notTaken{};
    std::array<LeanCounter, kSceneLaneStageCount>     stages{};
    std::array<LeanCounter, kSceneLaneMemoCount>      memoApplied{}, memoDeclined{};
    LeanCounter                                       runs, runDraws;
    std::array<LeanCounter, kDrawRunBucketCount>      runBuckets{};
    std::array<LeanCounter, kDrawRunBreakCount>       runBreaks{};
    LeanCounter                                       targetFast, targetSlow, epochFast, renewServed;
    LeanCounter                                       prefetchPredHit, prefetchPredMiss;
    std::array<LeanCounter, kSceneLaneEpochFateCount> epochSlow{}, epochSlowNewFrame{};
    std::array<LeanCounter, kSceneLaneMovedByCount>   epochMovedBy{};
};

Totals totals;

void CountClosedRun(const std::optional<DrawRunClosed>& closed) noexcept
{
    if (!closed)
        return;
    LeanAdd(totals.runs, 1);
    LeanAdd(totals.runDraws, closed->length);
    LeanAdd(totals.runBuckets[DrawRunBucket(closed->length)], 1);
    LeanAdd(totals.runBreaks[static_cast<std::size_t>(closed->reason)], 1);
}

constexpr std::array<std::string_view, kSceneLaneStageCount> kStageNames{ "views", "key_match", "checks", "queries", "target", "capture", "tail", "ledger" };

struct Outcome
{
    bool            kept        = false;
    SceneLaneReason reason      = SceneLaneReason::Busy;
    bool            tailDropped = false;
};

Outcome refused(SceneLaneReason reason) noexcept
{
    return { false, reason, false };
}

SceneLaneReason reasonOf(SceneLaneServe served) noexcept
{
    switch (served)
    {
        case SceneLaneServe::Off:
            return SceneLaneReason::Off;
        case SceneLaneServe::NoBucket:
            return SceneLaneReason::NoBucket;
        case SceneLaneServe::NoEntry:
            return SceneLaneReason::NoEntry;
        case SceneLaneServe::Stale:
            return SceneLaneReason::Stale;
        case SceneLaneServe::Stamp:
            return SceneLaneReason::Stamp;
        case SceneLaneServe::Record:
            return SceneLaneReason::Record;
        case SceneLaneServe::Facts:
            return SceneLaneReason::Facts;
        case SceneLaneServe::Slots:
            return SceneLaneReason::Slots;
        case SceneLaneServe::Verify:
            return SceneLaneReason::Verify;
        case SceneLaneServe::Changed:
            return SceneLaneReason::Changed;
        case SceneLaneServe::NoViews:
            return SceneLaneReason::NoViews;
        case SceneLaneServe::RenewEpoch:
            return SceneLaneReason::RenewEpoch;
        case SceneLaneServe::RenewLeader:
            return SceneLaneReason::RenewLeader;
        case SceneLaneServe::RenewChanged:
            return SceneLaneReason::RenewChanged;
        case SceneLaneServe::RenewVerify:
            return SceneLaneReason::RenewVerify;
        case SceneLaneServe::Hit:
        case SceneLaneServe::Rejected:
        case SceneLaneServe::Failed:
        case SceneLaneServe::Count:
            break;
    }
    return SceneLaneReason::Failed;
}

// On refusal, abandon any draft (`begun` names it) and abort the open root
// before retrying.
Outcome serve(const SceneLaneParts& parts, SceneLaneClock& clock, bool& begun) noexcept
{
    const auto& submission = NativeLaneSubmission();
    if (!submission.stateRead)
        return refused(SceneLaneReason::NoViews);

    switch (parts.assembler->BeginLane(submission))
    {
        case NativeFrameAssembler::LaneBegin::Ready:
            begun = true;
            LeanAdd(totals.targetFast, 1);
            break;
        case NativeFrameAssembler::LaneBegin::Mode:
        case NativeFrameAssembler::LaneBegin::Draft:
            return refused(SceneLaneReason::Draft);
        case NativeFrameAssembler::LaneBegin::Target:
            LeanAdd(totals.targetSlow, 1);
            return refused(SceneLaneReason::Target);
        case NativeFrameAssembler::LaneBegin::EndedSet:
            return refused(SceneLaneReason::EndedSet);
    }
    clock.Mark(SceneLaneStage::Target);

    SceneLaneEpochIo epoch;
    epoch.on          = parts.epoch;
    epoch.decoded     = parts.assembler->LaneDecoded();
    const auto served = parts.scene.ServeLane(submission, clock, epoch, parts.renew);
    const bool taken  = served == SceneLaneServe::Hit || served == SceneLaneServe::Rejected;
    NoteSceneLanePrefetch(epoch.prefetch);
    if (epoch.on && epoch.fate != SceneLaneEpochFate::Off && (taken || epoch.fate == SceneLaneEpochFate::Verify))
    {
        if (epoch.fate == SceneLaneEpochFate::Fast)
            LeanAdd(totals.epochFast, 1);
        else
        {
            const auto fate = static_cast<std::size_t>(epoch.fate);
            LeanAdd(totals.epochSlow[fate], 1);
            if (epoch.newFrame)
                LeanAdd(totals.epochSlowNewFrame[fate], 1);
            if (epoch.fate == SceneLaneEpochFate::Moved)
                LeanAdd(totals.epochMovedBy[static_cast<std::size_t>(epoch.movedBy)], 1);
        }
    }
    if (!taken)
        return refused(reasonOf(served));
    if (epoch.fate == SceneLaneEpochFate::Fast)
        parts.assembler->ReplayLaneQueries(epoch.counts);

    // Keep the root even when the hit was discarded.
    begun = false;
    if (served == SceneLaneServe::Hit && epoch.renewed)
        LeanAdd(totals.renewServed, 1);
    NoteNativeDrawFamilyBuilt(parts.sceneIndex);
    bool captured = false;
    if (served == SceneLaneServe::Hit)
    {
        auto* const hit = PendingNativeDrawHit();
        captured        = hit && parts.assembler->FinishLane(*hit, submission);
    }
    else
        parts.assembler->RejectLane();
    clock.Mark(SceneLaneStage::Tail);

    // As the chain's began lambda ends: a ledger that throws leaves the draw without its record.
    try
    {
        BeginLaneDrawLedger(*parts.ledger, submission.hook, submission.caller);
    }
    catch (...)
    {
    }
    clock.Mark(SceneLaneStage::Ledger);
    return { true, SceneLaneReason::Busy, !captured };
}

Outcome run(const PPCContext& ctx, const std::uint8_t* base, SceneLaneClock& clock, NativeDrawToken& token) noexcept
{
    const void* lane = nullptr;
    switch (OpenNativeLaneRoot(ctx, base, token, &lane))
    {
        case NativeLaneOpen::Opened:
            break;
        case NativeLaneOpen::Off:
            return refused(SceneLaneReason::Off);
        case NativeLaneOpen::Busy:
            return refused(SceneLaneReason::Busy);
        case NativeLaneOpen::Diagnostics:
            return refused(SceneLaneReason::Diagnostics);
    }
    const auto& parts   = *static_cast<const SceneLaneParts*>(lane);
    bool        begun   = false;
    auto        outcome = serve(parts, clock, begun);
    if (outcome.kept)
    {
        NoteNativeLaneTaken();
        return outcome;
    }
    if (begun)
        parts.assembler->AbandonLane();
    AbortNativeLaneRoot(token);
    return outcome;
}

} // namespace

void PublishSceneLane(NativeDrawDispatcher& dispatcher, const SceneLaneParts* parts) noexcept
{
    // The gate goes up after the parts and comes down before them.
    if (!parts)
        sceneLaneEnabled.store(false, std::memory_order_relaxed);
    dispatcher.SetLane(parts);
    if (parts)
    {
        if (parts->renew)
            sceneLaneRenewSeen.store(true, std::memory_order_relaxed);
        sceneLaneEnabled.store(true, std::memory_order_relaxed);
    }
}

void SetSceneLaneRunStats(bool on) noexcept
{
    SetLedgerMode(kLedgerModeStats, on);
    completion::CompletionLedger::SetEventSerial(on);
}

void SetSceneLaneDrawRuns(bool on) noexcept
{
    SetLedgerMode(kLedgerModeRuns, on);
    completion::CompletionLedger::SetDrawRunsInUse(on);
}

namespace
{

void BeginPlainDraw(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller)
{
    // A hit's worker reports its verdict. The early read only picks the call; the
    // slot is read again after it, as a ledger callback may have emptied it.
    if (!PendingNativeDrawHit())
    {
        ledger.BeginDraw(hook, caller);
        if (auto* const hit = PendingNativeDrawHit())
            if (const auto record = ledger.DetachDraw())
                hit->ledger = { record->span, record->index, true };
        return;
    }
    const auto record = ledger.BeginDetachedDraw(hook, caller);
    if (!record)
        return;
    if (auto* const hit = PendingNativeDrawHit())
        hit->ledger = { record->span, record->index, true };
    else
        ledger.ReopenDraw(*record);
}

// ExtendDrawRun takes no ledger lock, so no ledger callback can empty the hit slot after the caller's check.
// The first draw is opened already published: BeginDrawRun's caller can deliver failure callbacks that
// take the ledger lock, and a sealing event must not wait for a draw in that window.
void BeginRunDraw(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller)
{
    using Ledger = completion::CompletionLedger;
    auto& run    = laneDrawRun;
    try
    {
        auto* const   hit     = PendingNativeDrawHit();
        std::uint64_t ordinal = 0;
        if (hit && run && ledger.ExtendDrawRun(*run, hook, caller, &ordinal))
        {
            hit->ledger = { run->span, Ledger::RunDrawHandle(*run, ordinal).index, true };
            ledger.PublishDrawRun(*run);
            return;
        }
        run = ledger.BeginDrawRun(hook, caller, true);
        if (!run)
            return;
        if (auto* const now = PendingNativeDrawHit())
        {
            now->ledger = { run->span, Ledger::RunDrawHandle(*run, 0).index, true };
            return;
        }
        ledger.ReopenDrawRun(*run);
        run.reset();
    }
    catch (...)
    {
        // The ledger could not track this draw (an allocation failed): fail the session with a named
        // cause, formatting and allocating nothing.
        run.reset();
        ledger.FailRunBookkeeping(caller);
    }
}

// BeginDrawLedger with the run tally on: the same begin, with the ledger's event serials read under its own
// lock, so no event between two draws, and no draw of another thread, is missed or absorbed.
void BeginTalliedDraw(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller, bool lane)
{
    const bool pending  = PendingNativeDrawHit() != nullptr;
    const bool laneDraw = lane && pending;
    auto&      tracker  = BoundRunTracker(&ledger);

    completion::CompletionLedger::EventSerials serials;
    serials.trackThread = laneDraw;
    if (!pending)
    {
        ledger.BeginDraw(hook, caller, &serials);
        CountClosedRun(tracker.Chain(serials.before));
        if (auto* const hit = PendingNativeDrawHit())
            if (const auto record = ledger.DetachDraw())
                hit->ledger = { record->span, record->index, true };
        return;
    }
    const auto record = ledger.BeginDetachedDraw(hook, caller, &serials);
    if (!laneDraw)
        CountClosedRun(tracker.Chain(serials.before));
    else if (record && serials.after != serials.before)
    {
        CountClosedRun(tracker.Begin(serials.before, caller, serials.threadChanged));
        tracker.Seen(serials.after);
    }
    else
        CountClosedRun(tracker.NoRecord());
    if (!record)
        return;
    if (auto* const hit = PendingNativeDrawHit())
        hit->ledger = { record->span, record->index, true };
    else
        ledger.ReopenDraw(*record);
}

void BeginModedDraw(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller, bool lane, std::uint8_t mode)
{
    if ((mode & kLedgerModeRuns) && lane && PendingNativeDrawHit())
        BeginRunDraw(ledger, hook, caller);
    else if ((mode & kLedgerModeStats) && !(mode & kLedgerModeRuns))
        BeginTalliedDraw(ledger, hook, caller, lane);
    else
        BeginPlainDraw(ledger, hook, caller);
}

} // namespace

void RecordNativeDrawHit(const NativeDrawSubmission& submission, NativeDrawHit& hit, std::optional<NativeDrawReason> verdict, const NativeHitRecord& record)
{
    record(submission, verdict, hit.ledger.open ? std::optional<completion::CompletionLedger::DetachedDraw>({ hit.ledger.span, hit.ledger.index }) : std::nullopt, submission.hook == NativeDrawHook::IndexedBuffer);
}

void BeginDrawLedger(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller)
{
    if (const auto mode = laneLedgerMode.load(std::memory_order_relaxed)) [[unlikely]]
        BeginModedDraw(ledger, hook, caller, false, mode);
    else
        BeginPlainDraw(ledger, hook, caller);
}

void BeginLaneDrawLedger(completion::CompletionLedger& ledger, NativeDrawHook hook, std::uint32_t caller)
{
    if (const auto mode = laneLedgerMode.load(std::memory_order_relaxed)) [[unlikely]]
        BeginModedDraw(ledger, hook, caller, true, mode);
    else
        BeginPlainDraw(ledger, hook, caller);
}

bool TryNativeSceneLane(const PPCContext& ctx, const std::uint8_t* base, bool diagnostics, NativeDrawToken& token) noexcept
{
    const auto caller = static_cast<std::uint32_t>(ctx.lr);
    if (std::ranges::find(kSceneDrawCallers, caller) == kSceneDrawCallers.end())
        return false;
    LeanAdd(totals.tried, 1);
    // Time the attempt when the taken count read here is one short of a multiple of
    // kSceneLaneSampleEvery. The count is shared by all threads.
    const bool                                      sampled = (totals.taken.Read() + 1) % kSceneLaneSampleEvery == 0;
    std::array<std::uint64_t, kSceneLaneStageCount> sums{};
    SceneLaneClock                                  clock(sampled ? &sums : nullptr);
    const auto                                      started = sampled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    Outcome outcome;
    if (diagnostics)
        outcome = refused(SceneLaneReason::Diagnostics);
    else if (!IndexedBufferConsumeRequested())
        outcome = refused(SceneLaneReason::Off);
    else
        outcome = run(ctx, base, clock, token);
    if (!outcome.kept)
    {
        LeanAdd(totals.notTaken[static_cast<std::size_t>(outcome.reason)], 1);
        return false;
    }
    LeanAdd(totals.taken, 1);
    if (outcome.tailDropped)
        LeanAdd(totals.tailDropped, 1);
    if (sampled)
    {
        LeanAdd(totals.samples, 1);
        LeanAdd(totals.totalNanoseconds, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()));
        for (std::size_t i = 0; i < sums.size(); ++i)
            LeanAdd(totals.stages[i], sums[i]);
    }
    return true;
}

void NoteSceneLanePrefetch(SuccessorOutcome outcome) noexcept
{
    if (outcome != SuccessorOutcome::None)
        LeanAdd(outcome == SuccessorOutcome::Hit ? totals.prefetchPredHit : totals.prefetchPredMiss, 1);
}

void NoteNativeSceneLaneConsume(bool consumed) noexcept
{
    LeanAdd(consumed ? totals.consumed : totals.refused, 1);
}

void NoteSceneLaneMemo(SceneLaneMemo memo, bool applied) noexcept
{
    LeanAdd((applied ? totals.memoApplied : totals.memoDeclined)[static_cast<std::size_t>(memo)], 1);
}

SceneLaneCounts SnapshotSceneLaneCounts() noexcept
{
    SceneLaneCounts counts;
    if ((laneLedgerMode.load(std::memory_order_relaxed) & kLedgerModeStats) && runTracker.Generation() == runStatsGeneration.load(std::memory_order_relaxed))
        CountClosedRun(runTracker.Flush());
    for (std::size_t i = 0; i < kSceneLaneMemoCount; ++i)
    {
        counts.memoApplied[i]  = totals.memoApplied[i].Read();
        counts.memoDeclined[i] = totals.memoDeclined[i].Read();
    }
    counts.runStatsOn = (laneLedgerMode.load(std::memory_order_relaxed) & kLedgerModeStats) != 0;
    counts.runs       = totals.runs.Read();
    counts.runDraws   = totals.runDraws.Read();
    for (std::size_t i = 0; i < counts.runBuckets.size(); ++i)
        counts.runBuckets[i] = totals.runBuckets[i].Read();
    for (std::size_t i = 0; i < counts.runBreaks.size(); ++i)
        counts.runBreaks[i] = totals.runBreaks[i].Read();
    counts.tried            = totals.tried.Read();
    counts.taken            = totals.taken.Read();
    counts.consumed         = totals.consumed.Read();
    counts.refused          = totals.refused.Read();
    counts.tailDropped      = totals.tailDropped.Read();
    counts.targetFast       = totals.targetFast.Read();
    counts.targetSlow       = totals.targetSlow.Read();
    counts.epochFast        = totals.epochFast.Read();
    counts.renewOn          = sceneLaneRenewSeen.load(std::memory_order_relaxed);
    counts.renewServed      = totals.renewServed.Read();
    counts.prefetchOn       = SceneLaneSuccessorPrefetchOn();
    counts.prefetchPredHit  = totals.prefetchPredHit.Read();
    counts.prefetchPredMiss = totals.prefetchPredMiss.Read();
    for (std::size_t i = 0; i < counts.epochSlow.size(); ++i)
    {
        counts.epochSlow[i]         = totals.epochSlow[i].Read();
        counts.epochSlowNewFrame[i] = totals.epochSlowNewFrame[i].Read();
    }
    for (std::size_t i = 0; i < counts.epochMovedBy.size(); ++i)
        counts.epochMovedBy[i] = totals.epochMovedBy[i].Read();
    for (std::size_t i = 0; i < counts.epochBumps.size(); ++i)
        counts.epochBumps[i] = SceneInputBumps(static_cast<SceneInputSource>(i));
    counts.samples          = totals.samples.Read();
    counts.totalNanoseconds = totals.totalNanoseconds.Read();
    for (std::size_t i = 0; i < counts.notTaken.size(); ++i)
        counts.notTaken[i] = totals.notTaken[i].Read();
    for (std::size_t i = 0; i < counts.stageNanoseconds.size(); ++i)
        counts.stageNanoseconds[i] = totals.stages[i].Read();
    return counts;
}

void ResetSceneLaneCounts() noexcept
{
    runStatsGeneration.fetch_add(1, std::memory_order_relaxed);
    totals.runs.Reset();
    totals.runDraws.Reset();
    for (auto& count : totals.runBuckets)
        count.Reset();
    for (auto& count : totals.runBreaks)
        count.Reset();
    totals.tried.Reset();
    totals.taken.Reset();
    totals.consumed.Reset();
    totals.refused.Reset();
    totals.tailDropped.Reset();
    totals.targetFast.Reset();
    totals.targetSlow.Reset();
    totals.epochFast.Reset();
    totals.renewServed.Reset();
    totals.prefetchPredHit.Reset();
    totals.prefetchPredMiss.Reset();
    sceneLaneRenewSeen.store(false, std::memory_order_relaxed);
    for (auto& count : totals.epochSlow)
        count.Reset();
    for (auto& count : totals.epochSlowNewFrame)
        count.Reset();
    for (auto& count : totals.epochMovedBy)
        count.Reset();
    totals.samples.Reset();
    totals.totalNanoseconds.Reset();
    for (auto& count : totals.notTaken)
        count.Reset();
    for (auto& count : totals.stages)
        count.Reset();
    for (std::size_t i = 0; i < kSceneLaneMemoCount; ++i)
    {
        totals.memoApplied[i].Reset();
        totals.memoDeclined[i].Reset();
    }
}

std::string FormatSceneLaneCounts(const SceneLaneCounts& counts)
{
    std::string text = std::format(" tried={} taken={} taken_consumed={} taken_refused={}", counts.tried, counts.taken, counts.consumed, counts.refused);
    if (counts.tailDropped)
        text += std::format(" tail_dropped={}", counts.tailDropped);
    for (std::size_t i = 0; i < counts.notTaken.size(); ++i)
        if (counts.notTaken[i])
            text += std::format(" not_taken_{}={}", kSceneLaneReasonNames[i], counts.notTaken[i]);
    text += std::format(" sampled_every={} samples={} total_ns={}", kSceneLaneSampleEvery, counts.samples, counts.totalNanoseconds);
    for (std::size_t i = 0; i < counts.stageNanoseconds.size(); ++i)
        text += std::format(" {}_ns={}", kStageNames[i], counts.stageNanoseconds[i]);
    for (std::size_t i = 0; i < counts.memoApplied.size(); ++i)
        text += std::format(" {}_applied={} {}_declined={}", kSceneLaneMemoNames[i], counts.memoApplied[i], kSceneLaneMemoNames[i], counts.memoDeclined[i]);
    text += std::format(" target_fast={} target_slow={} epoch_fast={}", counts.targetFast, counts.targetSlow, counts.epochFast);
    if (counts.renewOn)
        text += std::format(" renew_served={}", counts.renewServed);
    if (counts.prefetchOn)
        text += std::format(" prefetch_pred_hit={} prefetch_pred_miss={}", counts.prefetchPredHit, counts.prefetchPredMiss);
    for (std::size_t i = 0; i < counts.epochSlow.size(); ++i)
        if (const auto fate = static_cast<SceneLaneEpochFate>(i); fate != SceneLaneEpochFate::Off && fate != SceneLaneEpochFate::Fast)
            text += std::format(" epoch_slow_{}={} epoch_slow_{}_newframe={}", kSceneLaneEpochFateNames[i], counts.epochSlow[i], kSceneLaneEpochFateNames[i], counts.epochSlowNewFrame[i]);
    for (std::size_t i = 1; i < counts.epochMovedBy.size(); ++i)
        text += std::format(" epoch_moved_by_{}={}", kSceneLaneMovedByNames[i], counts.epochMovedBy[i]);
    for (std::size_t i = 0; i < counts.epochBumps.size(); ++i)
        text += std::format(" epoch_bump_{}={}", kSceneInputSourceNames[i], counts.epochBumps[i]);
    if (counts.runStatsOn)
    {
        text += std::format(" run_runs={} run_draws={}", counts.runs, counts.runDraws);
        for (std::size_t i = 0; i < counts.runBuckets.size(); ++i)
            text += std::format(" run_len_{}={}", kDrawRunBucketNames[i], counts.runBuckets[i]);
        for (std::size_t i = 0; i < counts.runBreaks.size(); ++i)
            text += std::format(" run_break_{}={}", kDrawRunBreakNames[i], counts.runBreaks[i]);
        text += " run_open_bound=1_per_thread";
    }
    return text;
}

std::atomic<bool> shadowRaceProbeOn{ false };

namespace
{

constexpr std::uint64_t kRaceLogLimit = 4;
constexpr std::size_t   kRaceDevices  = 8;

struct RaceOwner
{
    std::atomic<std::uint32_t> device{ 0 };
    std::atomic<std::uint64_t> thread{ 0 };
};

struct RaceTotals
{
    std::atomic<std::uint64_t>                                    probed{ 0 }, otherLogged{ 0 };
    std::array<std::atomic<std::uint64_t>, kShadowRaceClassCount> changed{}, logged{};
    std::array<std::atomic<std::uint64_t>, 2>                     draws{}, otherThread{};
    std::array<RaceOwner, kRaceDevices>                           owners;
};

RaceTotals race;

constexpr std::array<std::string_view, kShadowRaceClassCount> kRaceClassNames{ "constants", "masks", "clip", "key", "fetch", "header" };

// The thread's id as a number; never zero.
std::uint64_t raceThread() noexcept
{
    const auto id = static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    return id ? id : 1;
}

} // namespace

void SetShadowRaceProbe(bool on) noexcept
{
    shadowRaceProbeOn.store(on, std::memory_order_relaxed);
}

void NoteShadowRaceProbe(const std::array<ShadowRaceChange, kShadowRaceClassCount>& found) noexcept
{
    race.probed.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < found.size(); ++i)
    {
        if (!found[i].changed)
            continue;
        race.changed[i].fetch_add(1, std::memory_order_relaxed);
        if (race.logged[i].fetch_add(1, std::memory_order_relaxed) >= kRaceLogLimit)
            continue;
        try
        {
            REXLOG_INFO("Native shadow race: class={} offset={:#06x} before={:08X} after={:08X} thread={:X}", kRaceClassNames[i], found[i].offset, found[i].before, found[i].after, raceThread());
        }
        catch (...)
        {
        }
    }
}

void NoteShadowRaceDraw(std::uint32_t graphics, ShadowRaceHook hook) noexcept
{
    if (!graphics)
        return;
    const auto self  = raceThread();
    RaceOwner* owner = nullptr;
    for (auto& candidate : race.owners)
    {
        auto device = candidate.device.load(std::memory_order_relaxed);
        if (!device && candidate.device.compare_exchange_strong(device, graphics, std::memory_order_relaxed))
            device = graphics;
        if (device == graphics)
        {
            owner = &candidate;
            break;
        }
    }
    const auto index = static_cast<std::size_t>(hook);
    race.draws[index].fetch_add(1, std::memory_order_relaxed);
    if (!owner)
        return;
    auto first = owner->thread.load(std::memory_order_relaxed);
    if (!first)
    {
        if (owner->thread.compare_exchange_strong(first, self, std::memory_order_relaxed))
            first = self;
    }
    if (first != self)
    {
        race.otherThread[index].fetch_add(1, std::memory_order_relaxed);
        if (race.otherLogged.fetch_add(1, std::memory_order_relaxed) < kRaceLogLimit)
            try
            {
                REXLOG_INFO("Native shadow race: device {:08X} is owned by thread {:X}; a {} draw arrived on thread {:X}", graphics, first, hook == ShadowRaceHook::Lane ? "lane" : "chain", self);
            }
            catch (...)
            {
            }
    }
}

ShadowRaceCounts SnapshotShadowRaceCounts() noexcept
{
    ShadowRaceCounts counts;
    counts.probed = race.probed.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < counts.changed.size(); ++i)
        counts.changed[i] = race.changed[i].load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < counts.draws.size(); ++i)
    {
        counts.draws[i]       = race.draws[i].load(std::memory_order_relaxed);
        counts.otherThread[i] = race.otherThread[i].load(std::memory_order_relaxed);
    }
    for (const auto& owner : race.owners)
        counts.devices += owner.device.load(std::memory_order_relaxed) != 0;
    return counts;
}

void ResetShadowRaceProbe() noexcept
{
    race.probed.store(0, std::memory_order_relaxed);
    race.otherLogged.store(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kShadowRaceClassCount; ++i)
    {
        race.changed[i].store(0, std::memory_order_relaxed);
        race.logged[i].store(0, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < race.draws.size(); ++i)
    {
        race.draws[i].store(0, std::memory_order_relaxed);
        race.otherThread[i].store(0, std::memory_order_relaxed);
    }
    for (auto& owner : race.owners)
    {
        owner.device.store(0, std::memory_order_relaxed);
        owner.thread.store(0, std::memory_order_relaxed);
    }
}

std::string FormatShadowRaceCounts(const ShadowRaceCounts& counts)
{
    if (!ShadowRaceProbeOn())
        return {};
    std::string text = std::format(" shadow_race_probed={}", counts.probed);
    for (std::size_t i = 0; i < counts.changed.size(); ++i)
        text += std::format(" shadow_race_{}={}", kRaceClassNames[i], counts.changed[i]);
    text += std::format(" shadow_race_draws_chain={} shadow_race_draws_lane={} shadow_race_other_thread_chain={} shadow_race_other_thread_lane={} shadow_race_devices={}", counts.draws[0], counts.draws[1], counts.otherThread[0], counts.otherThread[1], counts.devices);
    return text;
}

} // namespace rerevved::gpu::guest_d3d
