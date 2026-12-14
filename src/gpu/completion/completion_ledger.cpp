#include "completion_ledger.h"

#include "gpu/diagnostics/wait_windows.h"
#include "gpu/guest_d3d/ring_stubs.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace rerevved::gpu::completion
{
namespace
{

using guest_d3d::NativeDrawHook;
using guest_d3d::NativeDrawMode;
using guest_d3d::NativeDrawReason;

struct Record
{
    ProgressKind   kind     = ProgressKind::Unmodeled;
    std::uint32_t  address  = 0;
    std::uint32_t  target   = 0;
    std::uint32_t  value    = 0;
    std::uint32_t  extra    = 0;
    std::uint32_t  flags    = 0;
    std::uint32_t  mask     = 0;
    std::uint64_t  sequence = 0;
    NativeDrawHook hook     = NativeDrawHook::IndexedBuffer;
    bool           pending  = false;
    bool           skipped  = false;
};

struct Span
{
    std::uint64_t                  id = 0;
    std::vector<Record>            records;
    std::optional<std::uint32_t>   writePointer;
    bool                           sealed = false;
    std::optional<std::uint32_t>   deferred;
    std::uint32_t                  deferredDwords = 0;
    std::uint64_t                  kickOrder      = 0;
    std::optional<std::uint64_t>   startsList;
    std::optional<std::thread::id> thread;
    std::uint32_t                  pending = 0;
    std::string                    unowned;
    std::size_t                    unownedRecord = 0;
    bool                           partial       = false;
    std::uint64_t                  lastAdmitted = 0, hostTarget = 0;
    bool                           flushed = false;
    std::size_t                    applied = 0;
    std::string                    flushWait;
    std::uint8_t                   stage = 0;
#if REREVVED_DEVELOPER
    struct Trace
    {
        std::uint64_t fenceAt = 0, closed = 0, front = 0, flushed = 0, lastIncomplete = 0, seen = 0, written = 0;
    } trace;
#endif
};

struct PendingSubmit
{
    std::uint32_t physical = 0, dwords = 0, site = 0;
    std::uint64_t epoch  = 0;
    bool          worker = false;
};

// Per-thread worker state, keyed by ledger. A thread_local dies with its
// thread, so a later thread that reuses a host thread id inherits none of it.
struct ThreadMarks
{
    std::set<std::uint64_t>                replay;
    std::map<std::uint64_t, PendingSubmit> pending;
};

thread_local ThreadMarks threadMarks;

std::atomic<std::uint64_t> nextLedgerId{ 1 };
std::atomic<bool>          eventSerialOn{ false };
std::atomic<bool>          drawRunsInUse{ false };

std::string describe(const Record& record)
{
    if (record.kind == ProgressKind::Draw)
        return std::format("draw {} from {:#010x}", guest_d3d::NativeDrawHookName(record.hook), record.address);
    return std::format("{} at {:#010x}", ProgressKindName(record.kind), record.address);
}

bool writeGuestImage(IGuestProgressSink& sink, const guest_d3d::GuestResolveImage& image)
{
    if (image.runs.empty())
        return sink.WriteGuestImage(image.physical, image.bytes);
    for (const auto& run : image.runs)
    {
        if (!run.length || run.offset > image.bytes.size() || run.length > image.bytes.size() - run.offset ||
            image.physical > UINT32_MAX - run.offset)
            return false;
    }
    for (const auto& run : image.runs)
    {
        if (!sink.WriteGuestImage(image.physical + run.offset, std::span(image.bytes).subspan(run.offset, run.length)))
            return false;
    }
    return true;
}

std::string censusKey(const LedgerFailure& failure)
{
    static constexpr std::string_view kCounters[] = { "op mark ", "discard point ", "epoch ", "recorded ", "through " };
    auto                              key         = std::format("{}|{:08X}|", ProgressKindName(failure.kind), failure.address);
    const std::string_view            detail      = failure.detail;
    for (std::size_t i = 0; i < detail.size();)
    {
        key += detail[i++];
        if (i < detail.size() && detail[i] >= '0' && detail[i] <= '9' && std::any_of(std::begin(kCounters), std::end(kCounters), [&](std::string_view counter)
                                                                                     {
                                                                                         return key.ends_with(counter);
                                                                                     }))
        {
            while (i < detail.size() && detail[i] >= '0' && detail[i] <= '9')
                ++i;
            key += '#';
        }
    }
    return key;
}

} // namespace

const char* LedgerSiteName(std::size_t site) noexcept
{
    static constexpr const char* kNames[kLedgerSiteCount] = {
        "Unknown",
        "CensusDrain",
        "InvalidateState",
        "Fence",
        "Callback",
        "ScratchWrite",
        "GpuTimestamp",
        "GpuWait",
        "BeginDraw",
        "ReopenDraw",
        "FinishDraw",
        "DetachDraw",
        "AbandonDraw",
        "BeginDrawRun",
        "SealDrawRun",
        "SettleDrawRunPrefix",
        "CancelDrawRun",
        "Resolve",
        "AwaitingResolveCopy",
        "FinishResolve",
        "Clear",
        "Unmodeled",
        "Barrier",
        "Swap",
        "Kick",
        "TiledProgress",
        "TiledSegment",
        "BeginTiledList",
        "Defer",
        "MarkReplayThread",
        "Suspend",
        "Resume",
        "AcquireDevice",
        "ReleaseDevice",
        "BeginDeviceOwnerSwap",
        "EndDeviceOwnerSwap",
        "ReplaySubmit",
        "DirectSubmit",
        "SilentSubmit",
        "RequestFence",
        "Fail",
        "CloseEpoch",
        "RegisterWriteback",
        "Pump",
        "BeginClose",
        "Close",
        "WithImageWrites",
        "Snapshot",
        "Outstanding",
        "AwaitingWritebackRegistration",
        "Failure",
        "Census",
        "TrySnapshot",
        "TryOutstanding",
        "BeginDetachedDraw"
    };
    return site < kLedgerSiteCount ? kNames[site] : "Unknown";
}

const char* ProgressKindName(ProgressKind kind) noexcept
{
    switch (kind)
    {
        case ProgressKind::InvalidateState:
            return "invalidate_state";
        case ProgressKind::Fence:
            return "fence";
        case ProgressKind::Callback:
            return "callback";
        case ProgressKind::ScratchWrite:
            return "scratch_write";
        case ProgressKind::GpuWait:
            return "gpu_wait";
        case ProgressKind::Draw:
            return "draw";
        case ProgressKind::Clear:
            return "clear";
        case ProgressKind::Resolve:
            return "resolve";
        case ProgressKind::Unmodeled:
            return "unmodeled";
        case ProgressKind::Swap:
            return "swap";
        case ProgressKind::Barrier:
            return "barrier";
    }
    return "unknown";
}

constexpr bool invalidatesIdle(LedgerSite site) noexcept
{
    switch (site)
    {
        case LedgerSite::Pump:
        case LedgerSite::Snapshot:
        case LedgerSite::Outstanding:
        case LedgerSite::TrySnapshot:
        case LedgerSite::TryOutstanding:
        case LedgerSite::Failure:
        case LedgerSite::Census:
        case LedgerSite::CensusDrain:
        case LedgerSite::WithImageWrites:
        case LedgerSite::AwaitingResolveCopy:
        case LedgerSite::AwaitingWritebackRegistration:
        case LedgerSite::BeginDraw:
        case LedgerSite::BeginDetachedDraw:
        case LedgerSite::ReopenDraw:
        case LedgerSite::FinishDraw:
        case LedgerSite::DetachDraw:
        case LedgerSite::AbandonDraw:
            return false;
        default:
            return true;
    }
}

struct CompletionLedger::State
{
    struct FrontbufferResolve
    {
        std::uint64_t span        = 0;
        std::size_t   index       = 0;
        std::uint32_t destination = 0;
    };

    LedgerConfig                                                               config;
    mutable std::mutex                                                         mutex;
    std::mutex                                                                 imageWrites;
    std::mutex                                                                 pumping;
    mutable std::mutex                                                         pollGate;
    mutable std::atomic<std::uint64_t>                                         pollGateWaits{ 0 };
    std::atomic<std::uint8_t>                                                  holder{ 0 };
    std::array<std::atomic<std::uint64_t>, kLedgerSiteCount>                   beginContendedBy{};
    std::array<std::atomic<std::uint64_t>, kLedgerSiteCount>                   beginWaitNs{};
    std::atomic<std::uint64_t>                                                 beginContended{ 0 };
    std::map<std::uint64_t, std::shared_ptr<CompletionLedger::DrawRunControl>> liveRuns;
    // Spans up to this id are gone to runs: a reset or close dropped them. Read without the lock by a
    // run draw's settle, so the hit of a dropped run frees without entering the ledger.
    std::atomic<std::uint64_t> runsDeadThrough{ 0 };
    std::uint32_t              runGeneration = 0;
    // The text of the one failure that must not allocate (failBookkeeping): two copies built with the ledger, one
    // moved into `failure` and one into the raised report.
    std::string bookkeepingText[2]{ "draw_run_bookkeeping_failed: out of memory", "draw_run_bookkeeping_failed: out of memory" };

    static std::uint64_t runKey(std::uint64_t span, std::size_t index) noexcept
    {
        return (span << 32) | static_cast<std::uint64_t>(index & 0xFFFFFFFFU);
    }

    std::uint64_t   eventSerial = 0;
    std::thread::id serialThread;

    void bumpEventSerial()
    {
        if (eventSerialOn.load(std::memory_order_relaxed)) [[unlikely]]
            ++eventSerial;
    }

    void serialsBefore(EventSerials* serials)
    {
        if (!serials)
            return;
        serials->before = eventSerial;
        if (serials->trackThread)
        {
            const auto self        = std::this_thread::get_id();
            serials->threadChanged = serialThread != self;
            serialThread           = self;
        }
    }

    std::atomic<std::uint64_t> change{ 0 };
    std::atomic<std::uint64_t> pumpSkipped{ 0 };
    // What the last full pass that ended on a host wait saw: a seqlock, written by the thread in
    // Pump under `pumping`, read by Pump before it takes `pumping`.
    std::atomic<std::uint64_t> idleSeq{ 0 }, idleTarget{ 0 }, idleChange{ 0 };
    std::atomic<bool>          idleValid{ false };
    std::atomic<std::uint64_t> tagBumps{ 0 };

    void bumpChange() noexcept
    {
        if (config.pumpIdleSkip)
            change.fetch_add(1, std::memory_order_release);
    }

    void setIdle(bool valid, std::uint64_t target, std::uint64_t seen) noexcept
    {
        const auto seq = idleSeq.load(std::memory_order_relaxed);
        idleSeq.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        idleValid.store(valid, std::memory_order_relaxed);
        idleTarget.store(target, std::memory_order_relaxed);
        idleChange.store(seen, std::memory_order_relaxed);
        idleSeq.store(seq + 2, std::memory_order_release);
    }

    bool idleSkippable(std::uint64_t& recordSeq, std::uint64_t& recordChange) const
    {
        const auto seq = idleSeq.load(std::memory_order_acquire);
        if (seq & 1)
            return false;
        const bool          valid  = idleValid.load(std::memory_order_relaxed);
        const std::uint64_t target = idleTarget.load(std::memory_order_relaxed);
        const std::uint64_t seen   = idleChange.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!valid || idleSeq.load(std::memory_order_relaxed) != seq || change.load(std::memory_order_acquire) != seen)
            return false;
        recordSeq    = seq;
        recordChange = seen;
        try
        {
            const auto gate = lockGate();
            return config.draws->Completed() < target;
        }
        catch (...)
        {
            return false;
        }
    }

    // Every ledger-side read of the source's completion count goes through here with the option on, so one poll cannot
    // take the source's try-lock from another. Lock order: ledger mutex, then pollGate. `held` means the caller owns the gate.
    std::uint64_t completedGated(bool held = false) const
    {
        if (!config.pumpIdleSkip || held)
            return config.draws->Completed();
        const auto gate = lockGate();
        return config.draws->Completed();
    }

    std::unique_lock<std::mutex> lockGate() const
    {
        std::unique_lock gate(pollGate, std::try_to_lock);
        if (!gate.owns_lock())
        {
            pollGateWaits.fetch_add(1, std::memory_order_relaxed);
            gate.lock();
        }
        return gate;
    }

    // Pump's first step, before `pumping` and pumpOwner, so an epoch close never sees a pump in
    // progress that is only polling. True when the pass is skipped.
    bool trySkipPass()
    {
        if (!config.pumpIdleSkip)
            return false;
#if REREVVED_DEVELOPER
        const auto passStart = now();
#endif
        std::uint64_t recordSeq = 0, recordChange = 0;
        if (!idleSkippable(recordSeq, recordChange))
            return false;
        pumpSkipped.fetch_add(1, std::memory_order_relaxed);
#if REREVVED_DEVELOPER
        if (const auto previous = lastPassEnd.load(std::memory_order_relaxed))
            guest_d3d::CountFenceSleep(lastReason.load(std::memory_order_relaxed), lastEarlier.load(std::memory_order_relaxed), guest_d3d::FenceWaitOverlap(previous, passStart));
        // Only while the record read is still current, so a poll that raced an epoch drop does not stamp.
        if (idleSeq.load(std::memory_order_acquire) == recordSeq && change.load(std::memory_order_acquire) == recordChange)
            skipIncomplete.store(now(), std::memory_order_relaxed);
        const auto passEnd = now();
        guest_d3d::CountFencePumpBusy(guest_d3d::FenceWaitOverlap(passStart, passEnd));
        guest_d3d::CountFenceBlock(lastReason.load(std::memory_order_relaxed), lastEarlier.load(std::memory_order_relaxed), guest_d3d::FenceWaitOpen());
        lastPassEnd.store(passEnd, std::memory_order_relaxed);
#endif
        return true;
    }
#if REREVVED_DEVELOPER
    std::atomic<std::uint64_t> skipIncomplete{ 0 };
#endif

    struct Tag
    {
        State&       state;
        std::uint8_t previous = 0;
        const bool   on;

        Tag(State& s, LedgerSite site)
        : state(s)
        , on(s.config.beginContention)
        {
            if (s.config.pumpIdleSkip && invalidatesIdle(site))
            {
                s.change.fetch_add(1, std::memory_order_release);
                s.tagBumps.fetch_add(1, std::memory_order_relaxed);
            }
            if (!on)
                return;
            previous = state.holder.load(std::memory_order_relaxed);
            state.holder.store(static_cast<std::uint8_t>(site), std::memory_order_relaxed);
        }

        ~Tag()
        {
            if (on)
                state.holder.store(previous, std::memory_order_relaxed);
        }
    };

    void waitContended(std::unique_lock<std::mutex>& lock)
    {
        const auto site = std::min<std::size_t>(holder.load(std::memory_order_relaxed), kLedgerSiteCount - 1);
        beginContended.fetch_add(1, std::memory_order_relaxed);
        beginContendedBy[site].fetch_add(1, std::memory_order_relaxed);
        const auto start = std::chrono::steady_clock::now();
        lock.lock();
        const auto waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
        beginWaitNs[site].fetch_add(static_cast<std::uint64_t>(waited), std::memory_order_relaxed);
    }

    // The thread inside Pump, so a re-entrant epoch close never waits for itself.
    std::atomic<std::thread::id>                                     pumpOwner;
    std::map<std::thread::id, std::pair<std::uint64_t, std::size_t>> openResolves;
    std::deque<Span>                                                 spans;
    std::uint64_t                                                    nextSpan = 1;
    std::map<std::thread::id, std::pair<std::uint64_t, std::size_t>> openDraws;

    struct DrawSlot
    {
        std::thread::id thread;
        std::uint64_t   span  = 0;
        std::size_t     index = 0;
        bool            open  = false;
    };

    std::vector<DrawSlot>           drawSlots;
    std::vector<FrontbufferResolve> frontbuffer;
    std::uint32_t                   writeback = 0;
    bool                            closed    = false;
    bool                            closing   = false;
    bool                            settling  = false;
    // Held images not yet settled by their holder; the debt survives an epoch
    // close, since the assembler keeps the images. Shared with the holder.
    std::shared_ptr<GuestImageDebt> imageDebt    = std::make_shared<GuestImageDebt>();
    bool                            epochPartial = false;
    std::optional<LedgerFailure>    failure;
    // The failing record's span; it and every later span never release.
    std::optional<std::uint64_t>       failedSpan;
    LedgerSnapshot                     stats;
    std::vector<CensusForm>            census;
    std::map<std::string, std::size_t> censusIndex;
    std::vector<LedgerFailure>         censusFresh;
    // Whether censusFresh may be nonempty; written under mutex, read without it.
    std::atomic<bool> censusPending{ false };

    struct Held
    {
        std::optional<std::uint32_t> buffer;
        Record                       record;
        std::optional<std::uint64_t> list;
    };

    struct TiledList
    {
        std::uint64_t                          id = 0;
        std::map<std::uint32_t, std::uint32_t> segments;
    };

    struct ReplayPointer
    {
        std::uint32_t pointer = 0;
        std::uint64_t order   = 0;
    };

    const std::uint64_t          id          = nextLedgerId++;
    std::uint64_t                submitEpoch = 0;
    std::deque<TiledList>        lists;
    std::optional<std::uint64_t> activeList;
    std::uint64_t                nextList = 1;
    std::vector<Held>            held;
    // The newest replay kick; RPTR may pass it once nothing kicked before it is unreleased.
    std::optional<ReplayPointer>                      replayPointer;
    std::uint64_t                                     kicks     = 0;
    std::uint32_t                                     timestamp = 0;
    bool                                              suspended = false;
    std::optional<std::thread::id>                    ownerSwapThread;
    bool                                              ownerSwapSawSwap = false;
    std::optional<std::thread::id>                    deviceOwner;
    bool                                              epochWork = false;
    std::shared_ptr<CompletionLedger::DrawRunControl> openRun;

#if REREVVED_DEVELOPER
    std::array<std::pair<std::uint32_t, std::uint64_t>, 64> fenceSpans{};
    std::size_t                                             fenceSpanNext = 0, fenceSpanCount = 0;
    std::atomic<std::uint64_t>                              lastPassEnd{ 0 };
    std::atomic<guest_d3d::FenceBlock>                      lastReason{ guest_d3d::FenceBlock::State };
    std::atomic<bool>                                       lastEarlier{ false };

    static std::uint64_t now() noexcept
    {
        return diagnostics::WaitWindows::Now();
    }

    struct ReleasedTrace
    {
        Span::Trace   trace;
        std::uint64_t hostTarget = 0;
        bool          draws      = false;
    };

    void                  noteFenceSpan(const ReleasedTrace& span) const;
    guest_d3d::FenceBlock blockReason(const Span& front, bool hostWait, bool& earlier) const;
#endif

    using Raised = std::optional<LedgerFailure>;

    void openSpan()
    {
        Span span;
        span.id = nextSpan++;
        spans.push_back(std::move(span));
    }

    Span* find(std::uint64_t id)
    {
        if (spans.empty() || id < spans.front().id || id - spans.front().id >= spans.size())
            return nullptr;
        return &spans[static_cast<std::size_t>(id - spans.front().id)];
    }

    bool accepting() const
    {
        return !closed && !failure;
    }

    bool releasable(const Span& span) const
    {
        return !closed && (!failedSpan || span.id < *failedSpan);
    }

    void releaseRunHold(CompletionLedger::DrawRunControl& run)
    {
        if (run.released || !(run.word.load(std::memory_order_acquire) & CompletionLedger::DrawRunControl::kSealed) ||
            run.settled < (run.word.load(std::memory_order_acquire) >> 2))
            return;
        run.released = true;
        if (auto* span = find(run.span); span && run.index < span->records.size() && span->records[run.index].pending)
        {
            span->records[run.index].pending = false;
            --span->pending;
        }
    }

    // Every ledger event calls this first, before reading or changing any state.
    void sealRuns(Raised& raised)
    {
        bumpEventSerial();
        if (!openRun)
            return;
        const auto run = std::move(openRun);
        openRun.reset();
        using Control = CompletionLedger::DrawRunControl;
        run->word.fetch_or(Control::kSealed, std::memory_order_acq_rel);
        if (run->thread != std::this_thread::get_id())
        {
            const auto limit    = std::chrono::steady_clock::now() + config.runPublishLimit;
            bool       timedOut = false;
            for (unsigned spins = 0; run->word.load(std::memory_order_acquire) & Control::kPublishing; ++spins)
            {
                std::this_thread::yield();
                if ((spins & 0xFF) == 0xFF && std::chrono::steady_clock::now() > limit)
                {
                    // The producer may have published during the last yield: only a draw still unpublished now times out.
                    timedOut = (run->word.load(std::memory_order_acquire) & Control::kPublishing) != 0;
                    break;
                }
            }
            // The one verdict of the timeout: the event that sealed raises it, like any failure, and
            // its own notify delivers it after the lock.
            if (timedOut && (config.failRunPublishTimeout || drawRunsInUse.load(std::memory_order_relaxed)))
                fail(std::format("draw_run_publish_timeout: {} counted draws, one never published", run->word.load(std::memory_order_acquire) >> 2), ProgressKind::Draw, run->caller, run->span, raised);
        }
        releaseRunHold(*run);
    }

    void fail(std::string detail, ProgressKind kind, std::uint32_t address, std::uint64_t span, Raised& raised)
    {
        if (failure)
            return;
        sealRuns(raised);
        // A seal's own timeout may have failed the session already: that stays its one verdict.
        if (failure)
            return;
        bumpChange();
        failure    = LedgerFailure{ std::move(detail), kind, address };
        failedSpan = span;
        // The failure is set, so a throwing copy must still reach the app's callback: it gets the preallocated
        // report instead of nothing.
        try
        {
            raised = failure;
        }
        catch (...)
        {
            raised.emplace(LedgerFailure{ std::move(bookkeepingText[1]), kind, address });
        }
    }

    // fail() for a run's bookkeeping that could not allocate: no formatting and no allocation, so it cannot itself
    // fail; the session always ends. Under mutex.
    void failBookkeeping(std::uint64_t span, std::uint32_t address, Raised& raised) noexcept
    {
        if (failure)
            return;
        if (openRun)
        {
            openRun->word.fetch_or(CompletionLedger::DrawRunControl::kSealed, std::memory_order_acq_rel);
            openRun.reset();
        }
        bumpChange();
        failure.emplace(LedgerFailure{ std::move(bookkeepingText[0]), ProgressKind::Draw, address });
        failedSpan = span;
        raised.emplace(LedgerFailure{ std::move(bookkeepingText[1]), ProgressKind::Draw, address });
    }

    bool censusing() const
    {
        return config.mode == NativeDrawMode::Census;
    }

    void count(LedgerFailure failure)
    {
        auto key   = censusKey(failure);
        auto found = censusIndex.find(key);
        if (found == censusIndex.end() && census.size() + 1 >= kCensusFormLimit)
        {
            failure = { "census_forms_overflow", ProgressKind::Unmodeled, 0 };
            key     = "overflow";
            found   = censusIndex.find(key);
        }
        if (found == censusIndex.end())
        {
            found = censusIndex.emplace(std::move(key), census.size()).first;
            census.push_back({ failure, 0 });
            censusFresh.push_back(std::move(failure));
            if (config.reservedDrawSlot)
                censusPending.store(true, std::memory_order_release);
        }
        ++census[found->second].count;
    }

    bool unown(Span& span, std::size_t index, std::string reason, bool alwaysFail, Raised& raised)
    {
        bumpChange();
        if (settling)
        {
            ++stats.epochSettleFaults;
            return false;
        }
        const Record record = index < span.records.size() ? span.records[index] : Record{};
        if (record.kind == ProgressKind::Unmodeled)
            stats.unmodeledEmitter = record.address;
        if (closing && !alwaysFail)
        {
            if (span.unowned.empty())
            {
                span.unowned       = std::move(reason);
                span.unownedRecord = index;
            }
            return false;
        }
        if (!alwaysFail && censusing())
        {
            count({ std::move(reason), record.kind, record.address });
            if (index < span.records.size())
                span.records[index].skipped = true;
            span.partial = true;
            epochPartial = true;
            return true;
        }
        if (alwaysFail || config.mode == NativeDrawMode::Strict)
            fail(reason, record.kind, record.address, span.id, raised);
        if (!span.unowned.empty())
            return false;
        span.unowned       = std::move(reason);
        span.unownedRecord = index;
        return false;
    }

    bool replayThread() const
    {
        return ownerSwapThread != std::this_thread::get_id() && threadMarks.replay.contains(id);
    }

    // The worker only replays recorded segments, so no progress record may
    // come from its thread.
    bool onReplayThread(std::string_view what, ProgressKind kind, std::uint32_t address, Raised& raised)
    {
        if (!replayThread())
            return false;
        fail(std::format("progress_on_replay_thread {} at {:#010x}", what, address), kind, address, spans.back().id, raised);
        return true;
    }

    std::optional<PendingSubmit> takePending()
    {
        const auto found = threadMarks.pending.find(id);
        if (found == threadMarks.pending.end())
            return std::nullopt;
        const auto pending = found->second;
        threadMarks.pending.erase(found);
        if (pending.epoch != submitEpoch)
            return std::nullopt;
        return pending;
    }

    bool hasPending() const
    {
        const auto found = threadMarks.pending.find(id);
        return found != threadMarks.pending.end() && found->second.epoch == submitEpoch;
    }

    const Held* sideHeld() const
    {
        for (const auto& entry : held)
            if (entry.buffer)
                return &entry;
        return nullptr;
    }

    void failHeld(const Held& entry, Raised& raised)
    {
        fail(entry.buffer ? std::format("end_tiling_buffer_not_submitted {:#010x}", *entry.buffer) : std::string("first_pass_callback_not_submitted"),
             entry.record.kind,
             entry.record.address,
             spans.back().id,
             raised);
    }

    void attachHeld(Span& span, std::uint32_t buffer)
    {
        std::erase_if(held, [&](const Held& entry)
                      {
                          if (entry.buffer != buffer)
                              return false;
                          append(span, entry.record);
                          if (entry.list)
                              span.startsList = entry.list;
                          return true;
                      });
    }

    void startList(const Span& span)
    {
        if (!span.startsList)
            return;
        activeList = span.startsList;
        while (!lists.empty() && lists.front().id < *span.startsList)
            lists.pop_front();
        ++stats.tiledListsStarted;
    }

    const TiledList* findList(std::uint64_t list) const
    {
        for (const auto& entry : lists)
            if (entry.id == list)
                return &entry;
        return nullptr;
    }

    Span& admit(Raised& raised, ProgressKind kind, std::uint32_t address, bool allowHeld = false)
    {
        sealRuns(raised);
        auto&      span   = spans.back();
        const auto thread = std::this_thread::get_id();
        onReplayThread(ProgressKindName(kind), kind, address, raised);
        if (suspended && ownerSwapThread != thread)
            fail(std::format("device_suspended_record {} at {:#010x}", ProgressKindName(kind), address), kind, address, span.id, raised);
        if (const auto* entry = sideHeld(); entry && !allowHeld)
            failHeld(*entry, raised);
        if (!span.thread)
            span.thread = thread;
        else if (*span.thread != thread && !span.records.empty())
            fail("second_submit_thread", ProgressKind::Unmodeled, 0, span.id, raised);
        return span;
    }

    void settleDraw(Span& span, std::size_t index, std::uint64_t sequence, NativeDrawHook hook, std::uint32_t caller, std::optional<NativeDrawReason> verdict, std::string_view refusal, Raised& raised)
    {
        span.records[index].sequence = sequence;
        if (!verdict)
            span.lastAdmitted = std::max(span.lastAdmitted, sequence);
        else
        {
            const bool skip = config.mode == NativeDrawMode::Skip;
            if (config.mode != NativeDrawMode::Strict && !closing)
                ++stats.skipped[static_cast<std::size_t>(*verdict)];
            // Only a raster draw with no native route may be skipped; other
            // reasons carry guest effects or an unknown contract. Its shaders are not
            // inspected, so skip mode assumes such a draw does no memexport.
            if (skip && *verdict == NativeDrawReason::NoNativeRoute)
            {
                span.partial = true;
                epochPartial = true;
            }
            else
                unown(span,
                      index,
                      std::format("draw {} from {:#010x}: {}{}{}{}", guest_d3d::NativeDrawHookName(hook), caller, guest_d3d::NativeDrawReasonName(*verdict), skip ? "_not_skippable" : "", refusal.empty() ? "" : "; ", refusal),
                      false,
                      raised);
        }
    }

    Span* detached(const CompletionLedger::DetachedDraw& draw)
    {
        if (closed)
            return nullptr;
        auto* span = find(draw.span);
        if (!span || draw.index >= span->records.size() || !span->records[draw.index].pending || span->records[draw.index].kind != ProgressKind::Draw)
            return nullptr;
        if (accepting() || releasable(*span))
            return span;
        span->records[draw.index].pending = false;
        --span->pending;
        return nullptr;
    }

    std::size_t admittedRecord(const Span& span) const
    {
        for (std::size_t index = span.records.size(); index-- > 0;)
            if (span.records[index].sequence == span.lastAdmitted)
                return index;
        return span.records.size();
    }

    // Resolve 0x8269E520 has no return before its copy-word hook at 0x8269E8A0
    // and reserves no ring space before it, so another record from the same
    // thread proves the hook never ran for the open resolve.
    void abandonOpenResolve(Raised& raised)
    {
        sealRuns(raised);
        if (config.reservedDrawSlot && openResolves.empty())
            return;
        const auto open = openResolves.find(std::this_thread::get_id());
        if (open == openResolves.end())
            return;
        const auto [id, index] = open->second;
        openResolves.erase(open);
        auto* span = find(id);
        if (!span || !span->records[index].pending)
            return;
        span->records[index].pending = false;
        --span->pending;
        unown(*span, index, "resolve_copy_not_captured", false, raised);
    }

    void abandonStaleDraw(std::thread::id thread, Raised& raised)
    {
        const auto abandonStale = [&](std::uint64_t id, std::size_t staleIndex)
        {
            if (auto* span = find(id); span && span->records[staleIndex].pending)
            {
                span->records[staleIndex].pending = false;
                --span->pending;
                unown(*span, staleIndex, "draw_abandoned", false, raised);
            }
        };
        if (config.reservedDrawSlot)
        {
            if (const auto stale = takeOpenDraw(thread))
                abandonStale(stale->first, stale->second);
        }
        else if (const auto stale = openDraws.find(thread); stale != openDraws.end())
        {
            abandonStale(stale->second.first, stale->second.second);
            openDraws.erase(stale);
        }
    }

    std::optional<std::pair<std::uint64_t, std::size_t>> takeOpenDraw(std::thread::id thread)
    {
        if (config.reservedDrawSlot)
        {
            for (auto& slot : drawSlots)
            {
                if (slot.thread != thread)
                    continue;
                if (!slot.open)
                    return std::nullopt;
                slot.open = false;
                return std::pair{ slot.span, slot.index };
            }
            return std::nullopt;
        }
        const auto found = openDraws.find(thread);
        if (found == openDraws.end())
            return std::nullopt;
        const auto open = found->second;
        openDraws.erase(found);
        return open;
    }

    void beginOpenDraw(std::thread::id thread, std::uint64_t span, std::size_t index)
    {
        if (!config.reservedDrawSlot)
        {
            openDraws[thread] = { span, index };
            return;
        }
        for (auto& slot : drawSlots)
        {
            if (slot.thread == thread)
            {
                slot = { thread, span, index, true };
                return;
            }
        }
        drawSlots.push_back({ thread, span, index, true });
    }

    bool beginDraw(NativeDrawHook hook, std::uint32_t caller, Raised& raised)
    {
        if (!accepting())
            return false;
        abandonOpenResolve(raised);
        const auto thread = std::this_thread::get_id();
        abandonStaleDraw(thread, raised);
        auto&      span  = admit(raised, ProgressKind::Draw, caller);
        const auto index = append(span, { .kind = ProgressKind::Draw, .address = caller, .hook = hook, .pending = true });
        ++span.pending;
        beginOpenDraw(thread, span.id, index);
        return true;
    }

    std::size_t append(Span& span, Record record)
    {
        if (record.kind == ProgressKind::Draw || record.kind == ProgressKind::Clear || record.kind == ProgressKind::Resolve)
            epochWork = true;
#if REREVVED_DEVELOPER
        if (record.kind == ProgressKind::Fence)
        {
            span.trace.fenceAt        = now();
            fenceSpans[fenceSpanNext] = { record.value, span.id };
            fenceSpanNext             = (fenceSpanNext + 1) % fenceSpans.size();
            fenceSpanCount            = std::min(fenceSpanCount + 1, fenceSpans.size());
        }
#endif
        span.records.push_back(record);
        bumpEventSerial();
        return span.records.size() - 1;
    }

    std::uint64_t drop(bool count, Raised& raised)
    {
        sealRuns(raised);
        bumpChange();
        liveRuns.clear();
        runsDeadThrough.store(nextSpan - 1, std::memory_order_release);
#if REREVVED_DEVELOPER
        skipIncomplete.store(0, std::memory_order_relaxed);
#endif
        std::uint64_t resolved = 0;
        for (const auto& span : spans)
        {
            if (count && (span.writePointer || !span.records.empty()))
                ++stats.spansDropped;
            for (const auto& record : span.records)
                if (record.kind == ProgressKind::Resolve)
                    resolved = std::max(resolved, record.sequence);
        }
        spans.clear();
        openDraws.clear();
        for (auto& slot : drawSlots)
            slot.open = false;
        frontbuffer.clear();
        openResolves.clear();
        ++submitEpoch;
        lists.clear();
        activeList.reset();
        held.clear();
        replayPointer.reset();
        epochPartial = false;
        openSpan();
        return resolved;
    }

    DrainTally unapplied() const
    {
        return unapplied(imageDebt->Held());
    }

    DrainTally unapplied(std::uint64_t images) const
    {
        DrainTally tally;
        tally.replays = replayPointer.has_value();
        tally.images  = images;
        for (const auto& entry : held)
        {
            tally.callbacks += entry.record.kind == ProgressKind::Callback;
            tally.resolves += entry.record.kind == ProgressKind::Resolve;
            tally.held += entry.record.kind != ProgressKind::Callback && entry.record.kind != ProgressKind::Resolve;
        }
        for (const auto& span : spans)
        {
            if (span.writePointer || !span.records.empty())
                ++tally.spans;
            for (auto index = span.applied; index < span.records.size(); ++index)
            {
                const auto& record = span.records[index];
                if (record.skipped)
                    continue;
                tally.callbacks += record.kind == ProgressKind::Callback;
                tally.resolves += record.kind == ProgressKind::Resolve;
            }
        }
        return tally;
    }

    // Outside both ledger locks, like FlushThrough: the draws side takes its own.
    void discard(std::uint64_t mark)
    {
        if (!mark || !config.draws)
            return;
        try
        {
            config.draws->DiscardGuestImagesThrough(mark);
        }
        catch (...)
        {
        }
    }

    bool write(std::uint32_t address, std::uint32_t value)
    {
        if (closed || !config.sink)
            return false;
        if (config.draws)
            config.draws->HostWriting(address, sizeof(value));
        const bool written = config.sink->WritePhysical(address, value);
        if (config.draws)
            config.draws->HostWrote(address, sizeof(value));
        return written;
    }

    void notify(const Raised& raised)
    {
        const bool skipDrain = config.reservedDrawSlot && !raised && !censusPending.load(std::memory_order_acquire);
        if (censusing() && config.census && !skipDrain)
        {
            std::vector<LedgerFailure> fresh;
            {
                std::lock_guard lock(mutex);
                Tag             tag(*this, LedgerSite::CensusDrain);
                if (config.reservedDrawSlot)
                    censusPending.store(false, std::memory_order_relaxed);
                fresh.swap(censusFresh);
            }
            for (const auto& form : fresh)
            {
                try
                {
                    config.census(form);
                }
                catch (...)
                {
                }
            }
        }
        if (!raised || !config.failed)
            return;
        try
        {
            config.failed(*raised);
        }
        catch (...)
        {
        }
    }

    static bool markSettled(CompletionLedger::DrawRunControl& control, std::uint64_t ordinal)
    {
        const auto word = static_cast<std::size_t>(ordinal / 64);
        if (word >= control.settledBits.size())
            control.settledBits.resize(word + 1, 0);
        const auto bit = std::uint64_t{ 1 } << (ordinal % 64);
        if (control.settledBits[word] & bit)
            return false;
        control.settledBits[word] |= bit;
        ++control.settled;
        while (control.lowFree / 64 < control.settledBits.size() && ((control.settledBits[control.lowFree / 64] >> (control.lowFree % 64)) & 1))
            ++control.lowFree;
        return true;
    }

    void settleRunDraw(Span& span, CompletionLedger::DrawRunControl& control, std::optional<std::uint64_t> ordinal, const CompletionLedger::DrawRunDraw& draw, bool& applied, Raised& raised)
    {
        const auto joined = control.word.load(std::memory_order_acquire) >> 2;
        const auto number = ordinal ? *ordinal : control.lowFree;
        bool       fresh  = false;
        if (number < joined)
        {
            try
            {
                fresh = markSettled(control, number);
            }
            catch (...)
            {
                failBookkeeping(span.id, span.records[control.index].address, raised);
                return;
            }
        }
        if (!fresh)
        {
            fail(std::format("draw_run_overrun: draw {} of {} joined {}", number, joined, number < joined ? "settled twice" : "was never joined"), ProgressKind::Draw, span.records[control.index].address, span.id, raised);
            return;
        }
        if (!accepting() && !releasable(span))
            return;
        applied      = true;
        auto& record = span.records[control.index];
        if (draw.unwound || draw.hook != record.hook || draw.caller != record.address)
            unown(span, control.index, "draw_abandoned", false, raised);
        else
        {
            settleDraw(span, control.index, draw.sequence, draw.hook, draw.caller, draw.verdict, draw.refusal, raised);
            if (!draw.verdict)
            {
                control.mark   = std::max(control.mark, draw.sequence);
                control.marked = true;
            }
        }
    }

    void settleRunHandle(const CompletionLedger::DetachedDraw& draw, const CompletionLedger::DrawRunDraw& item, LedgerSite site)
    {
        if (draw.span <= runsDeadThrough.load(std::memory_order_acquire))
            return;
        Raised raised;
        bool   wake = false;
        {
            std::lock_guard lock(mutex);
            Tag             tag(*this, site);
            if (closed)
                return;
            const auto index      = draw.index & 0xFFFFFFFFU;
            const auto generation = static_cast<std::uint32_t>((draw.index >> 32) & 0xFFFU);
            const auto ordinal    = static_cast<std::uint64_t>((draw.index >> 44) & 0x7FFFFU);
            const auto found      = liveRuns.find(runKey(draw.span, index));
            auto*      span       = find(draw.span);
            if (found == liveRuns.end() || !span || index >= span->records.size())
                return;
            const auto control = found->second;
            if ((control->generation & 0xFFFU) != generation)
                return;
            bool applied = false;
            // The draw is settled once marked: whatever the rest of its effects throws (formatting, census
            // bookkeeping), the hold is still released below, so the span cannot stay blocked on it.
            try
            {
                settleRunDraw(*span, *control, ordinal, item, applied, raised);
            }
            catch (...)
            {
                // The verdict's effects are unknown (a refusal that could not be formatted may not have failed the
                // session): fail it, noexcept, before the hold goes, so nothing orders past this draw.
                failBookkeeping(span->id, span->records[index].address, raised);
            }
            if (control->marked)
                span->records[index].sequence = control->mark;
            releaseRunHold(*control);
            wake = (applied || raised) && detachedWake(*span, raised);
        }
        notify(raised);
        if (wake)
            wakeWorker();
    }

    std::optional<std::pair<std::uint64_t, std::uint64_t>> runOwed(std::uint64_t span, std::size_t index) const
    {
        const auto found = liveRuns.find(runKey(span, index));
        if (found == liveRuns.end() || found->second->released)
            return std::nullopt;
        const auto joined = found->second->word.load(std::memory_order_acquire) >> 2;
        return std::pair{ joined - std::min(joined, found->second->settled), joined };
    }

    bool detachedWake(const Span& span, const Raised& raised) const
    {
        if (!config.reservedDrawSlot || raised.has_value() || ((span.writePointer || span.sealed) && !span.pending))
            return true;
        return !spans.empty() && spans.front().id != span.id && (spans.front().writePointer || spans.front().sealed);
    }

    void wakeWorker() const noexcept
    {
        if (!config.wake)
            return;
        try
        {
            config.wake();
        }
        catch (...)
        {
        }
    }

    bool apply(std::unique_lock<std::mutex>& lock, std::uint64_t id, Raised& raised);
};

CompletionLedger::CompletionLedger(LedgerConfig config)
: state(std::make_unique<State>())
{
    state->config = std::move(config);
    if (state->config.draws)
        state->config.draws->BindGuestImageDebt(state->imageDebt);
    if (state->config.reservedDrawSlot)
        state->drawSlots.reserve(8);
    state->openSpan();
}

CompletionLedger::~CompletionLedger() = default;

void CompletionLedger::SetEventSerial(bool on) noexcept
{
    eventSerialOn.store(on, std::memory_order_relaxed);
}

void CompletionLedger::SetDrawRunsInUse(bool on) noexcept
{
    drawRunsInUse.store(on, std::memory_order_relaxed);
}

void GuestImageDebt::Begin(std::uint64_t opMark) noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        marks_.try_emplace(opMark, Phase::Taking);
    }
    catch (...)
    {
    }
}

void GuestImageDebt::End(std::uint64_t opMark, bool held) noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        const auto      found = marks_.find(opMark);
        if (found == marks_.end())
        {
            untracked_ += held;
            return;
        }
        if (found->second == Phase::Held)
            return;
        if (held && found->second == Phase::Taking)
        {
            found->second = Phase::Held;
            ++held_;
        }
        else
            marks_.erase(found);
    }
    catch (...)
    {
    }
}

void GuestImageDebt::Retire(std::uint64_t opMark) noexcept
{
    std::lock_guard lock(mutex_);
    const auto      found = marks_.find(opMark);
    if (found == marks_.end())
        return;
    if (found->second == Phase::Taking)
        found->second = Phase::TakingRetired;
    else if (found->second == Phase::Held)
    {
        marks_.erase(found);
        --held_;
    }
}

void GuestImageDebt::Failed(std::uint64_t opMark) noexcept
{
    failures_.fetch_add(1, std::memory_order_relaxed);
    Retire(opMark);
}

std::uint64_t GuestImageDebt::Held() const noexcept
{
    std::lock_guard lock(mutex_);
    return held_ + untracked_;
}

std::optional<std::uint64_t> GuestImageDebt::TryHeld() const noexcept
{
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock())
        return std::nullopt;
    return held_ + untracked_;
}

std::size_t GuestImageDebt::Tracked() const noexcept
{
    std::lock_guard lock(mutex_);
    return marks_.size();
}

void CompletionLedger::InvalidateState(std::uint32_t emitter)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::InvalidateState);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        state->append(state->admit(raised, ProgressKind::InvalidateState, emitter), { .kind = ProgressKind::InvalidateState, .address = emitter, .value = 0x7FFF });
    }
    state->notify(raised);
}

void CompletionLedger::Fence(std::uint32_t block, std::uint32_t fence, std::uint32_t cursor, std::optional<std::uint32_t> deferredBuffer)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Fence);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        auto&        span = state->admit(raised, ProgressKind::Fence, 0x8269BCA8, deferredBuffer.has_value());
        const Record record{ .kind = ProgressKind::Fence, .address = 0x8269BCA8, .target = block, .value = fence, .extra = cursor };
        if (deferredBuffer)
        {
            state->held.push_back({ deferredBuffer, { .kind = ProgressKind::InvalidateState, .address = 0x8269BCA8, .value = 0x7FFF } });
            state->held.push_back({ deferredBuffer, record });
        }
        else
            state->append(span, record);
        state->stats.fenceBlock = block;
        if (state->writeback && block + kReadPointerOffset != state->writeback)
            state->fail(std::format("identity_mismatch: B+0x3C {:#010x} is not writeback {:#010x}", block + kReadPointerOffset, state->writeback),
                        ProgressKind::Fence,
                        0x8269BCA8,
                        span.id,
                        raised);
    }
    state->notify(raised);
}

void CompletionLedger::Callback(std::uint32_t                scratch,
                                std::uint32_t                function,
                                std::uint32_t                parameter,
                                std::uint32_t                flags,
                                std::optional<std::uint32_t> predicateMask,
                                std::optional<std::uint32_t> sideBuffer)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Callback);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        if ((flags & 6) == 0)
            flags |= 6;
        std::uint32_t mask = (flags >> 24) & 0x3F;
        if (!mask)
            mask = kCallbackMask;
        auto&        span = state->admit(raised, ProgressKind::Callback, 0x8269BF40);
        const Record record{ .kind = ProgressKind::Callback, .address = 0x8269BF40, .target = scratch, .value = function, .extra = parameter, .flags = flags, .mask = mask };
        if (predicateMask && *predicateMask != kFirstPassPredicate)
            state->unown(span, state->append(span, record), std::format("callback_predicated {:#x}", *predicateMask), false, raised);
        else if (mask != kCallbackMask)
            state->unown(span, state->append(span, record), std::format("callback_mask_{:#x}", mask), false, raised);
        // Both worker-kick callbacks wait for the callback buffer's own
        // submission: 0x8269BD98 raises G+0x2B00 at 0x8269BE4C before that kick,
        // and a worker woken earlier could lower it from zero at 0x826ABB2C.
        else if (sideBuffer)
        {
            for (auto& entry : state->held)
                if (!entry.buffer)
                    entry.buffer = sideBuffer;
            state->held.push_back({ sideBuffer, record, state->lists.empty() ? std::nullopt : std::optional{ state->lists.back().id } });
        }
        else if (predicateMask)
            state->held.push_back({ std::nullopt, record });
        else
            state->append(span, record);
    }
    state->notify(raised);
}

void CompletionLedger::ScratchWrite(std::uint32_t address, std::uint32_t value, std::uint32_t emitter)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::ScratchWrite);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        state->append(state->admit(raised, ProgressKind::ScratchWrite, emitter), { .kind = ProgressKind::ScratchWrite, .address = emitter, .target = address, .value = value });
    }
    state->notify(raised);
}

void CompletionLedger::GpuTimestamp(std::uint32_t address, std::uint32_t block)
{
    constexpr std::uint32_t kEmitter = 0x826A9BDC;
    State::Raised           raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::GpuTimestamp);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        auto& span = state->admit(raised, ProgressKind::ScratchWrite, kEmitter);
        if (address < block + kTimestampOffset || address >= block + kTimestampEnd || (address & 3) != 0)
            state->fail(std::format("timestamp_address_outside_block {:#010x}", address), ProgressKind::ScratchWrite, kEmitter, span.id, raised);
        else
        {
            if (++state->timestamp == 0)
                ++state->timestamp;
            state->append(span, { .kind = ProgressKind::ScratchWrite, .address = kEmitter, .target = address, .value = state->timestamp });
        }
    }
    state->notify(raised);
}

void CompletionLedger::GpuWait(std::uint32_t address, std::uint32_t reference, std::uint32_t emitter)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::GpuWait);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        state->append(state->admit(raised, ProgressKind::GpuWait, emitter), { .kind = ProgressKind::GpuWait, .address = emitter, .target = address, .value = reference });
    }
    state->notify(raised);
}

void CompletionLedger::BeginDraw(NativeDrawHook hook, std::uint32_t caller, EventSerials* serials)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::BeginDraw);
        state->serialsBefore(serials);
        const bool began = state->beginDraw(hook, caller, raised);
        if (serials)
            serials->after = state->eventSerial;
        if (!began)
            return;
    }
    state->notify(raised);
}

std::optional<CompletionLedger::DetachedDraw> CompletionLedger::BeginDetachedDraw(NativeDrawHook hook, std::uint32_t caller, EventSerials* serials)
{
    State::Raised               raised;
    std::optional<DetachedDraw> detached;
    {
        std::unique_lock lock(state->mutex, std::defer_lock);
        if (!state->config.beginContention)
            lock.lock();
        else if (!lock.try_lock())
            state->waitContended(lock);
        State::Tag tag(*state, LedgerSite::BeginDetachedDraw);
        state->serialsBefore(serials);
        const bool began = state->beginDraw(hook, caller, raised);
        if (serials)
            serials->after = state->eventSerial;
        if (const auto open = state->takeOpenDraw(std::this_thread::get_id()))
            detached = DetachedDraw{ open->first, open->second };
        if (!began)
            return detached;
    }
    state->notify(raised);
    return detached;
}

void CompletionLedger::ReopenDraw(const DetachedDraw& draw)
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::ReopenDraw);
    const auto*     span = state->find(draw.span);
    if (!span || draw.index >= span->records.size() || !span->records[draw.index].pending)
        return;
    state->beginOpenDraw(std::this_thread::get_id(), draw.span, draw.index);
}

void CompletionLedger::FinishDraw(std::uint64_t sequence, NativeDrawHook hook, std::uint32_t caller, std::optional<NativeDrawReason> verdict, std::string_view refusal)
{
    State::Raised raised;
    bool          releasable = false;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::FinishDraw);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        Span*       span  = nullptr;
        std::size_t index = 0;
        if (const auto open = state->takeOpenDraw(std::this_thread::get_id()))
        {
            span  = state->find(open->first);
            index = open->second;
            if (span && (!span->records[index].pending || span->records[index].hook != hook || span->records[index].address != caller))
            {
                if (span->records[index].pending)
                {
                    span->records[index].pending = false;
                    --span->pending;
                    state->unown(*span, index, "draw_abandoned", false, raised);
                }
                span = nullptr;
            }
        }
        if (!span)
        {
            span  = &state->admit(raised, ProgressKind::Draw, caller);
            index = state->append(*span, { .kind = ProgressKind::Draw, .address = caller, .hook = hook });
        }
        else
        {
            span->records[index].pending = false;
            --span->pending;
        }
        state->settleDraw(*span, index, sequence, hook, caller, verdict, refusal, raised);
        releasable = (span->writePointer || span->sealed) && !span->pending;
    }
    state->notify(raised);
    if (releasable)
        state->wakeWorker();
}

std::optional<CompletionLedger::DetachedDraw> CompletionLedger::DetachDraw()
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::DetachDraw);
    const auto      open = state->takeOpenDraw(std::this_thread::get_id());
    if (!open)
        return std::nullopt;
    return DetachedDraw{ open->first, open->second };
}

void CompletionLedger::FinishDraw(const DetachedDraw& draw, std::uint64_t sequence, NativeDrawHook hook, std::uint32_t caller, std::optional<NativeDrawReason> verdict, std::string_view refusal)
{
    if (draw.index & kRunDrawFlag) [[unlikely]]
        return state->settleRunHandle(draw, { sequence, hook, caller, verdict, refusal, false }, LedgerSite::FinishDraw);
    State::Raised raised;
    bool          wake = true;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::FinishDraw);
        auto*           span = state->detached(draw);
        if (!span)
            return;
        auto& record   = span->records[draw.index];
        record.pending = false;
        --span->pending;
        if (record.hook != hook || record.address != caller)
            state->unown(*span, draw.index, "draw_abandoned", false, raised);
        else
            state->settleDraw(*span, draw.index, sequence, hook, caller, verdict, refusal, raised);
        wake = state->detachedWake(*span, raised);
    }
    state->notify(raised);
    if (wake)
        state->wakeWorker();
}

void CompletionLedger::AbandonDraw(const DetachedDraw& draw)
{
    if (draw.index & kRunDrawFlag) [[unlikely]]
    {
        DrawRunDraw unwound;
        unwound.unwound = true;
        return state->settleRunHandle(draw, unwound, LedgerSite::AbandonDraw);
    }
    State::Raised raised;
    bool          wake = true;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::AbandonDraw);
        auto*           span = state->detached(draw);
        if (!span)
            return;
        span->records[draw.index].pending = false;
        --span->pending;
        state->unown(*span, draw.index, "draw_abandoned", false, raised);
        wake = state->detachedWake(*span, raised);
    }
    state->notify(raised);
    if (wake)
        state->wakeWorker();
}

std::optional<CompletionLedger::DrawRun> CompletionLedger::BeginDrawRun(NativeDrawHook hook, std::uint32_t caller, bool published)
{
    State::Raised          raised;
    std::optional<DrawRun> run;
    auto                   control = std::make_shared<DrawRunControl>();
    if (published)
        control->word.store(DrawRunControl::kOne, std::memory_order_relaxed);
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::BeginDrawRun);
        if (!state->accepting())
            return std::nullopt;
        // Any throw below fails the session in this same lock hold: after an unlock another thread's kick could
        // retire the span that holds no record for this draw, and the session would go on without it.
        std::uint64_t key      = 0;
        bool          inserted = false;
        try
        {
            state->abandonOpenResolve(raised);
            const auto thread = std::this_thread::get_id();
            state->abandonStaleDraw(thread, raised);
            control->threadBefore    = state->spans.back().thread;
            control->epochWorkBefore = state->epochWork;
            auto& span               = state->admit(raised, ProgressKind::Draw, caller);
            // The table entry first, so an allocation failure leaves no record behind: neither the run nor the
            // caller's hit would name it, and its span would hold for good.
            const auto index    = span.records.size();
            key                 = State::runKey(span.id, index);
            control->generation = ++state->runGeneration;
            state->liveRuns.try_emplace(key, control);
            inserted = true;
            state->append(span, { .kind = ProgressKind::Draw, .address = caller, .hook = hook, .pending = true });
            ++span.pending;
            control->thread = thread;
            control->ledger = state->id;
            control->hook   = hook;
            control->caller = caller;
            control->span   = span.id;
            control->index  = index;
            if (state->accepting())
                state->openRun = control;
            else
                control->word.store(DrawRunControl::kOne | DrawRunControl::kSealed, std::memory_order_relaxed);
            run = DrawRun{ span.id, index, std::move(control) };
        }
        catch (...)
        {
            if (inserted)
                state->liveRuns.erase(key);
            run.reset();
            state->failBookkeeping(state->spans.back().id, caller, raised);
        }
    }
    state->notify(raised);
    return run;
}

void CompletionLedger::FailRunBookkeeping(std::uint32_t caller) noexcept
{
    State::Raised raised;
    try
    {
        {
            std::lock_guard lock(state->mutex);
            if (state->closed)
                return;
            state->failBookkeeping(state->spans.back().id, caller, raised);
        }
        state->notify(raised);
    }
    catch (...)
    {
    }
}

bool CompletionLedger::ExtendDrawRun(const DrawRun& run, NativeDrawHook hook, std::uint32_t caller, std::uint64_t* ordinal) const noexcept
{
    auto* control = run.control.get();
    if (!control || control->ledger != state->id || control->thread != std::this_thread::get_id() || control->hook != hook || control->caller != caller)
        return false;
    auto word = control->word.load(std::memory_order_acquire);
    while (!(word & DrawRunControl::kSealed) && (word >> 2) < kMaxRunDraws)
        if (control->word.compare_exchange_weak(word, (word + DrawRunControl::kOne) | DrawRunControl::kPublishing, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            if (ordinal)
                *ordinal = word >> 2;
            return true;
        }
    return false;
}

void CompletionLedger::PublishDrawRun(const DrawRun& run) const noexcept
{
    if (auto* control = run.control.get(); control && control->ledger == state->id)
        control->word.fetch_and(~DrawRunControl::kPublishing, std::memory_order_release);
}

bool CompletionLedger::SealDrawRun(const DrawRun& run, std::uint64_t drawCount)
{
    auto* control = run.control.get();
    if (!control || control->ledger != state->id)
        return false;
    // Before the lock: a sealing event on another thread may hold it, waiting
    // for this producer to publish. Ending the run publishes its last draw.
    auto word = control->word.load(std::memory_order_acquire);
    while (!control->word.compare_exchange_weak(word, (word | DrawRunControl::kSealed) & ~DrawRunControl::kPublishing, std::memory_order_acq_rel, std::memory_order_acquire))
    {
    }
    const auto    joined = word >> 2;
    State::Raised raised;
    bool          agreed = false;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::SealDrawRun);
        if (state->closed)
            return false;
        if (state->openRun == run.control)
            state->openRun.reset();
        auto* span = state->find(run.span);
        if (!span || run.index >= span->records.size())
            return false;
        if (joined != drawCount)
            state->fail(std::format("draw_run_count_mismatch: sealed {} draws, {} joined", drawCount, joined), ProgressKind::Draw, span->records[run.index].address, span->id, raised);
        else
        {
            state->releaseRunHold(*control);
            agreed = true;
        }
    }
    state->notify(raised);
    return agreed;
}

bool CompletionLedger::SettleDrawRunPrefix(const DrawRun& run, std::span<const DrawRunDraw> draws)
{
    State::Raised raised;
    bool          applied = false;
    bool          wake    = false;
    bool          settled = true;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::SettleDrawRunPrefix);
        auto*           control = run.control.get();
        if (!control || control->ledger != state->id || state->closed || control->released)
            return false;
        auto* span = state->find(run.span);
        if (!span || run.index >= span->records.size())
            return false;
        const auto joined = control->word.load(std::memory_order_acquire) >> 2;
        if (control->settled + draws.size() > joined)
        {
            // Raised here, delivered by the notify below: never from inside the lock.
            state->fail(std::format("draw_run_overrun: settling {} draws after {}, {} joined", draws.size(), control->settled, joined), ProgressKind::Draw, span->records[run.index].address, span->id, raised);
            settled = false;
        }
        else
        {
            for (const auto& draw : draws)
            {
                try
                {
                    state->settleRunDraw(*span, *control, std::nullopt, draw, applied, raised);
                }
                catch (...)
                {
                    state->failBookkeeping(span->id, span->records[run.index].address, raised);
                }
            }
            if (control->marked)
                span->records[run.index].sequence = control->mark;
            state->releaseRunHold(*control);
            if (applied)
                wake = state->detachedWake(*span, raised);
        }
    }
    state->notify(raised);
    if (wake)
        state->wakeWorker();
    return settled;
}

bool CompletionLedger::ReopenDrawRun(const DrawRun& run)
{
    auto* control = run.control.get();
    if (!control || control->ledger != state->id)
        return false;
    auto word = control->word.load(std::memory_order_acquire);
    do
    {
        if ((word >> 2) != 1)
            return false;
    } while (!control->word.compare_exchange_weak(word, (word | DrawRunControl::kSealed) & ~DrawRunControl::kPublishing, std::memory_order_acq_rel, std::memory_order_acquire));
    State::Raised raised;
    bool          reopened = false;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::ReopenDraw);
        if (state->closed || control->released || control->settled != 0)
            return false;
        if (state->openRun == run.control)
            state->openRun.reset();
        const auto* span = state->find(run.span);
        if (!span || run.index >= span->records.size() || !span->records[run.index].pending)
            return false;
        try
        {
            // The slot first: its allocation can throw, which leaves the run as it was.
            state->beginOpenDraw(std::this_thread::get_id(), run.span, run.index);
            control->released = true;
            state->liveRuns.erase(State::runKey(run.span, run.index));
            reopened = true;
        }
        catch (...)
        {
            // Failed in this same lock hold, naming the run's own span: the record stays pending with nothing
            // to settle it, and a later relock could name another thread's span.
            state->failBookkeeping(run.span, control->caller, raised);
        }
    }
    state->notify(raised);
    return reopened;
}

bool CompletionLedger::CancelDrawRun(const DrawRun& run)
{
    auto* control = run.control.get();
    if (!control || control->ledger != state->id)
        return false;
    auto word = control->word.load(std::memory_order_acquire);
    do
    {
        if ((word >> 2) != 1)
            return false;
    } while (!control->word.compare_exchange_weak(word, (word | DrawRunControl::kSealed) & ~DrawRunControl::kPublishing, std::memory_order_acq_rel, std::memory_order_acquire));
    bool wake = false;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::CancelDrawRun);
        if (state->closed || control->released || control->settled != 0)
            return false;
        if (state->openRun == run.control)
            state->openRun.reset();
        auto* span = state->find(run.span);
        if (!span || run.index >= span->records.size() || !span->records[run.index].pending)
            return false;
        control->released = true;
        state->liveRuns.erase(State::runKey(run.span, run.index));
        span->records[run.index].pending = false;
        --span->pending;
        const bool last = run.index + 1 == span->records.size();
        if (last)
            span->records.pop_back();
        else
            span->records[run.index].kind = ProgressKind::InvalidateState;
        if (last && span->records.empty() && span->thread == control->thread)
            span->thread = control->threadBefore;
        bool work = control->epochWorkBefore;
        for (auto it = state->spans.begin() + static_cast<std::ptrdiff_t>(run.span - state->spans.front().id); it != state->spans.end(); ++it)
        {
            const std::size_t from = it->id == run.span ? run.index + (last ? 0 : 1) : 0;
            for (std::size_t i = from; i < it->records.size(); ++i)
            {
                const auto kind = it->records[i].kind;
                if (kind == ProgressKind::Swap)
                    work = false;
                else if (kind == ProgressKind::Draw || kind == ProgressKind::Clear || kind == ProgressKind::Resolve)
                    work = true;
            }
        }
        state->epochWork = work;
        wake             = state->detachedWake(*span, std::nullopt);
    }
    if (wake)
        state->wakeWorker();
    return true;
}

void CompletionLedger::Resolve(std::uint32_t call, std::optional<std::uint32_t> destination)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Resolve);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        auto&      span             = state->admit(raised, ProgressKind::Resolve, call);
        const auto index            = state->append(span, { .kind = ProgressKind::Resolve, .address = call, .value = destination.value_or(0) });
        span.records[index].pending = true;
        ++span.pending;
        state->openResolves[std::this_thread::get_id()] = { span.id, index };
    }
    state->notify(raised);
}

bool CompletionLedger::AwaitingResolveCopy() const
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::AwaitingResolveCopy);
    return state->accepting() && state->openResolves.contains(std::this_thread::get_id());
}

void CompletionLedger::FinishResolve(std::uint64_t opMark, bool frontbuffer, bool partial, std::string error)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::FinishResolve);
        if (!state->accepting())
            return;
        const auto open = state->openResolves.find(std::this_thread::get_id());
        if (open == state->openResolves.end())
            return;
        auto*      span  = state->find(open->second.first);
        const auto index = open->second.second;
        state->openResolves.erase(open);
        if (!span)
            return;
        auto& record    = span->records[index];
        record.sequence = opMark;
        if (frontbuffer && opMark && error.empty())
            state->frontbuffer.push_back({ span->id, index, record.value });
        else
        {
            record.pending = false;
            --span->pending;
            if (partial)
                error = "resolve_source_partial";
            if (!opMark && error.empty())
                error = "resolve_not_admitted";
            if (!error.empty())
                state->unown(*span, index, std::move(error), false, raised);
            else
                span->lastAdmitted = std::max(span->lastAdmitted, opMark);
        }
    }
    state->notify(raised);
}

void CompletionLedger::Clear(std::uint64_t opMark, std::string error)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Clear);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        auto&      span  = state->admit(raised, ProgressKind::Clear, 0x826A1D90);
        const auto index = state->append(span, { .kind = ProgressKind::Clear, .address = 0x826A1D90, .sequence = opMark });
        if ((!opMark || !error.empty()) && state->config.mode == NativeDrawMode::Skip)
        {
            // A clear writes only EDRAM. The assembler marks a rejected color
            // target's source partial, so a later guest-memory resolve still holds.
            span.partial        = true;
            state->epochPartial = true;
        }
        else if (!opMark || !error.empty())
            state->unown(span, index, error.empty() ? "clear_not_admitted" : std::move(error), false, raised);
        else
            span.lastAdmitted = std::max(span.lastAdmitted, opMark);
    }
    state->notify(raised);
}

void CompletionLedger::Unmodeled(std::uint32_t emitter)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Unmodeled);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        auto&      span  = state->admit(raised, ProgressKind::Unmodeled, emitter);
        const auto index = state->append(span, { .kind = ProgressKind::Unmodeled, .address = emitter });
        state->unown(span, index, std::format("unmodeled_emitter {:#010x}", emitter), false, raised);
    }
    state->notify(raised);
}

void CompletionLedger::Barrier(std::uint32_t emitter)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Barrier);
        if (!state->accepting())
            return;
        state->abandonOpenResolve(raised);
        state->append(state->admit(raised, ProgressKind::Barrier, emitter), { .kind = ProgressKind::Barrier, .address = emitter });
    }
    state->notify(raised);
}

bool CompletionLedger::Swap(std::uint32_t frontbufferPhysical)
{
    State::Raised raised;
    bool          partial = false;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Swap);
        if (!state->accepting())
            return false;
        state->abandonOpenResolve(raised);
        // EndTiling submits its side buffers before the frame's VdSwap.
        if (!state->held.empty())
            state->failHeld(state->held.front(), raised);
        state->append(state->admit(raised, ProgressKind::Swap, frontbufferPhysical), { .kind = ProgressKind::Swap, .value = frontbufferPhysical });
        for (const auto& resolve : state->frontbuffer)
        {
            auto* span = state->find(resolve.span);
            if (!span || !span->records[resolve.index].pending)
                continue;
            span->records[resolve.index].pending = false;
            --span->pending;
            if (resolve.destination != frontbufferPhysical)
                state->unown(*span, resolve.index, std::format("frontbuffer_resolve_mismatch: {:#010x} is not swap {:#010x}", resolve.destination, frontbufferPhysical), false, raised);
            else
            {
                span->records[resolve.index].flags = 1;
                span->lastAdmitted                 = std::max(span->lastAdmitted, span->records[resolve.index].sequence);
            }
        }
        state->frontbuffer.clear();
        state->epochWork = false;
        if (state->ownerSwapThread == std::this_thread::get_id())
            state->ownerSwapSawSwap = true;
        partial             = state->epochPartial;
        state->epochPartial = false;
        ++state->stats.swaps;
        if (partial)
            ++state->stats.partialSwaps;
    }
    state->notify(raised);
    state->wakeWorker();
    return partial;
}

void CompletionLedger::Kick(std::uint32_t writePointer)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Kick);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        const auto order   = ++state->kicks;
        const auto pending = state->takePending();
        if (pending && pending->worker)
        {
            Span* oldest = nullptr;
            bool  named  = false;
            for (auto& span : state->spans)
            {
                if (!span.deferred || span.writePointer)
                    continue;
                if (!oldest)
                    oldest = &span;
                if (*span.deferred == pending->physical)
                    named = true;
            }
            const auto tiled = [&](const State::TiledList& list)
            {
                const auto found = list.segments.find(pending->physical);
                return found != list.segments.end() && found->second == pending->dwords;
            };
            const auto* active = state->activeList ? state->findList(*state->activeList) : nullptr;
            const auto  other  = std::find_if(state->lists.begin(), state->lists.end(), tiled);
            if (oldest && *oldest->deferred == pending->physical && oldest->deferredDwords == pending->dwords)
            {
                oldest->writePointer = writePointer;
                oldest->kickOrder    = order;
#if REREVVED_DEVELOPER
                oldest->trace.closed = State::now();
#endif
                state->startList(*oldest);
            }
            else if (!named && active && tiled(*active))
            {
                state->replayPointer = State::ReplayPointer{ writePointer, order };
                ++state->stats.replaySubmits;
            }
            else if (!named && other != state->lists.end())
                state->fail(std::format("replay_submit_inactive_list {:#010x} dwords {}, list {} active {}",
                                        pending->physical,
                                        pending->dwords,
                                        other->id,
                                        state->activeList ? std::to_string(*state->activeList) : std::string("none")),
                            ProgressKind::Unmodeled,
                            pending->site,
                            oldest ? oldest->id : state->spans.back().id,
                            raised);
            else
                state->fail(std::format("replay_submit_unmatched {:#010x} dwords {}{}",
                                        pending->physical,
                                        pending->dwords,
                                        oldest ? std::format(", oldest deferred {:#010x} dwords {}", *oldest->deferred, oldest->deferredDwords) : std::string(", none deferred")),
                            ProgressKind::Unmodeled,
                            pending->site,
                            oldest ? oldest->id : state->spans.back().id,
                            raised);
        }
        else if (state->replayThread())
            state->fail(std::format("worker_kick_unattributed {:#010x}", writePointer), ProgressKind::Unmodeled, 0x8269BA90, state->spans.back().id, raised);
        else
        {
            state->abandonOpenResolve(raised);
            auto& span = state->admit(raised, ProgressKind::Unmodeled, 0x8269BA90, true);
            // Every main kick passes 0x8269BE5C; without it a held buffer cannot be matched.
            if (pending)
                state->attachHeld(span, pending->physical);
            else if (state->sideHeld())
                state->fail(std::format("main_kick_unattributed {:#010x}", writePointer), ProgressKind::Unmodeled, 0x8269BE5C, span.id, raised);
            span.writePointer = writePointer;
            span.kickOrder    = order;
#if REREVVED_DEVELOPER
            span.trace.closed = State::now();
#endif
            state->startList(span);
            state->openSpan();
        }
    }
    state->notify(raised);
    state->wakeWorker();
}

void CompletionLedger::TiledProgress(ProgressKind kind, std::uint32_t site)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::TiledProgress);
        if (!state->accepting())
            return;
        if (!state->onReplayThread(ProgressKindName(kind), kind, site, raised))
            state->fail(std::format("tiled_progress_{} at {:#010x}", ProgressKindName(kind), site), kind, site, state->spans.back().id, raised);
    }
    state->notify(raised);
}

void CompletionLedger::TiledSegment(std::uint32_t physical, std::uint32_t dwords)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::TiledSegment);
        if (!state->accepting())
            return;
        if (!state->onReplayThread("tiled_segment", ProgressKind::Unmodeled, 0x8269C4E8, raised))
        {
            if (state->lists.empty())
                state->fail(std::format("tiled_segment_without_list {:#010x}", physical), ProgressKind::Unmodeled, 0x8269C4E8, state->spans.back().id, raised);
            else
                state->lists.back().segments[physical] = dwords;
        }
    }
    state->notify(raised);
}

void CompletionLedger::BeginTiledList()
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::BeginTiledList);
    if (!state->accepting())
        return;
    state->lists.push_back({ state->nextList++, {} });
    state->stats.maxTiledLists = std::max<std::uint64_t>(state->stats.maxTiledLists, state->lists.size());
}

void CompletionLedger::Defer(std::uint32_t physical, std::uint32_t dwords)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Defer);
        if (!state->accepting())
            return;
        if (!state->onReplayThread("deferred_kick", ProgressKind::Unmodeled, 0x8269BDE8, raised))
        {
            state->abandonOpenResolve(raised);
            auto& span = state->admit(raised, ProgressKind::Unmodeled, 0x8269BDE8, true);
            state->attachHeld(span, physical);
            span.deferred       = physical;
            span.deferredDwords = dwords;
            ++state->stats.deferredSpans;
            state->openSpan();
        }
    }
    state->notify(raised);
    state->wakeWorker();
}

void CompletionLedger::MarkReplayThread()
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::MarkReplayThread);
        state->sealRuns(raised);
        threadMarks.replay.insert(state->id);
    }
    if (raised)
        state->notify(raised);
}

void CompletionLedger::Suspend()
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Suspend);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        if (state->suspended)
            state->fail("suspend_nested", ProgressKind::Unmodeled, 0x8268CFDC, state->spans.back().id, raised);
        state->suspended = true;
        ++state->stats.deviceSuspends;
    }
    state->notify(raised);
}

void CompletionLedger::Resume()
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Resume);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        if (!state->suspended)
            state->fail("resume_unsuspended", ProgressKind::Unmodeled, 0x8268D060, state->spans.back().id, raised);
        else if (state->ownerSwapThread)
            state->fail("resume_during_deferred_swap", ProgressKind::Unmodeled, 0x8268D060, state->spans.back().id, raised);
        state->suspended = false;
    }
    state->notify(raised);
}

void CompletionLedger::AcquireDevice()
{
    constexpr std::uint32_t kSite = 0x8268CF3C;
    State::Raised           raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::AcquireDevice);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        const auto thread = std::this_thread::get_id();
        auto&      span   = state->spans.back();
        if (state->deviceOwner && *state->deviceOwner != thread)
            state->fail("device_acquired_while_owned", ProgressKind::Unmodeled, kSite, span.id, raised);
        else
        {
            state->deviceOwner = thread;
            if (span.thread && *span.thread != thread && !state->ownerSwapThread)
            {
                if (!span.records.empty())
                    ++state->stats.deviceHandoffs;
                span.thread = thread;
            }
        }
    }
    state->notify(raised);
}

void CompletionLedger::ReleaseDevice()
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::ReleaseDevice);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        // A resolve left open here would otherwise wait on a thread that no
        // longer records.
        state->abandonOpenResolve(raised);
        if (state->deviceOwner == std::this_thread::get_id())
            state->deviceOwner.reset();
    }
    state->notify(raised);
}

void CompletionLedger::BeginDeviceOwnerSwap()
{
    constexpr std::uint32_t kSite = 0x826ABF7C;
    State::Raised           raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::BeginDeviceOwnerSwap);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        auto&       span = state->spans.back();
        std::string error;
        if (state->ownerSwapThread)
            error = "deferred_swap_nested";
        else if (!state->suspended)
            error = "deferred_swap_unsuspended";
        else if (!span.records.empty())
            error = "deferred_swap_span_open: " + describe(span.records.front());
        else if (!state->held.empty())
            error = "deferred_swap_held";
        else if (state->epochWork)
            error = "deferred_swap_epoch_open";
        if (!error.empty())
            state->fail(std::move(error), ProgressKind::Swap, kSite, span.id, raised);
        else
        {
            state->ownerSwapThread  = std::this_thread::get_id();
            state->ownerSwapSawSwap = false;
            span.thread             = state->ownerSwapThread;
            ++state->stats.deferredSwaps;
        }
    }
    state->notify(raised);
}

void CompletionLedger::EndDeviceOwnerSwap()
{
    constexpr std::uint32_t kSite = 0x826ABF94;
    State::Raised           raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::EndDeviceOwnerSwap);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        auto&       span = state->spans.back();
        std::string error;
        if (state->ownerSwapThread != std::this_thread::get_id())
            error = "deferred_swap_unopened";
        else if (!span.records.empty())
            error = "deferred_swap_unkicked: " + describe(span.records.front());
        else if (!state->ownerSwapSawSwap)
            error = "deferred_swap_unswapped";
        if (!error.empty())
            state->fail(std::move(error), ProgressKind::Swap, kSite, span.id, raised);
        else
        {
            state->ownerSwapThread.reset();
            span.thread.reset();
        }
    }
    state->notify(raised);
    state->wakeWorker();
}

void CompletionLedger::ReplaySubmit(std::uint32_t physical, std::uint32_t dwords, std::uint32_t site)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::ReplaySubmit);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        threadMarks.replay.insert(state->id);
        // 0x8269B900 kicks every packet it writes, so a second submit means a missed kick.
        if (state->hasPending())
            state->fail(std::format("replay_submit_unkicked {:#010x}", threadMarks.pending[state->id].physical), ProgressKind::Unmodeled, site, state->spans.back().id, raised);
        else
            threadMarks.pending[state->id] = { physical, dwords, site, state->submitEpoch, true };
    }
    state->notify(raised);
}

void CompletionLedger::DirectSubmit(std::uint32_t physical, std::uint32_t dwords)
{
    constexpr std::uint32_t kSite = 0x8269BE5C;
    State::Raised           raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::DirectSubmit);
        if (!state->accepting())
            return;
        state->sealRuns(raised);
        if (!state->onReplayThread("direct_submit", ProgressKind::Unmodeled, kSite, raised))
        {
            if (state->hasPending())
                state->fail(std::format("direct_submit_unkicked {:#010x}", threadMarks.pending[state->id].physical), ProgressKind::Unmodeled, kSite, state->spans.back().id, raised);
            else
                threadMarks.pending[state->id] = { physical, dwords, kSite, state->submitEpoch, false };
        }
    }
    state->notify(raised);
}

void CompletionLedger::SilentSubmit()
{
    constexpr std::uint32_t kSite = 0x8269BE5C;
    State::Raised           raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::SilentSubmit);
        if (!state->accepting())
            return;
        const auto pending = state->takePending();
        if (!pending)
            return;
        state->abandonOpenResolve(raised);
        auto& span = state->admit(raised, ProgressKind::Unmodeled, kSite, true);
        state->attachHeld(span, pending->physical);
        if (!span.records.empty())
        {
            span.sealed = true;
#if REREVVED_DEVELOPER
            span.trace.closed = State::now();
#endif
            state->startList(span);
            state->openSpan();
        }
    }
    state->notify(raised);
    state->wakeWorker();
}

void CompletionLedger::RequestFence(std::uint32_t fence, std::uint32_t block)
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::RequestFence);
    state->stats.requestedFence = fence;
    state->stats.fenceRequested = true;
    if (block)
        state->stats.fenceBlock = block;
}

void CompletionLedger::Fail(std::string detail, ProgressKind kind, std::uint32_t address, bool fatal)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Fail);
        if (state->closed)
            return;
        if (state->censusing() && !fatal)
            state->count({ std::move(detail), kind, address });
        else
            state->fail(std::move(detail), kind, address, state->spans.back().id, raised);
    }
    state->notify(raised);
    state->wakeWorker();
}

void CompletionLedger::CloseEpochWrites()
{
    CloseEpoch(false);
}

void CompletionLedger::BeginRingEpoch()
{
    CloseEpoch(true);
}

void CompletionLedger::CloseEpoch(bool begin)
{
    std::uint64_t dropped = 0;
    State::Raised raised;
    {
        std::lock_guard  writes(state->imageWrites);
        std::unique_lock lock(state->mutex);
        State::Tag       tag(*state, LedgerSite::CloseEpoch);
        const bool       live = !state->closed;
        DrainTally       outstanding;
        if (live)
            outstanding = state->unapplied();
        std::unique_lock serialized(state->pumping, std::defer_lock);
        const bool       reentrant = state->pumpOwner.load(std::memory_order_acquire) == std::this_thread::get_id();
        const bool       settle    = !begin && !reentrant && serialized.try_lock();
        if (live && !begin && !settle)
            ++state->stats.epochSettleSkipped;
        if (live && settle && !outstanding.empty())
        {
            try
            {
                PumpPass(true, &lock);
            }
            catch (...)
            {
                state->settling = false;
                if (!lock.owns_lock())
                    lock.lock();
                ++state->stats.epochSettleFailed;
            }
        }
        if (serialized.owns_lock())
            serialized.unlock();
        if (live)
        {
            const auto abandoned = state->unapplied();
            auto&      stats     = state->stats;
            ++stats.epochCloses;
            stats.epochClosesAbandoning += !abandoned.empty();
            stats.epochOutstanding += outstanding;
            stats.epochAbandoned += abandoned;
            stats.epochSettled += outstanding.minus(abandoned);
        }
        // The old block is about to be freed; RPTR waits for the next registration,
        // and the debt view shows no B until the new epoch reveals it. Cleared before
        // drop(), whose allocation can throw into a hook that swallows it.
        state->writeback        = 0;
        state->stats.fenceBlock = 0;
        if (begin)
            ++state->stats.ringEpoch;
        dropped = state->drop(live, raised);
    }
    if (raised)
        state->notify(raised);
    state->discard(dropped);
}

void CompletionLedger::RegisterWriteback(std::uint32_t pointer)
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::RegisterWriteback);
        if (state->closed)
            return;
        state->writeback = pointer;
        for (const auto& span : state->spans)
            for (const auto& record : span.records)
                if (record.kind == ProgressKind::Fence && record.target + kReadPointerOffset != pointer)
                    state->fail(std::format("identity_mismatch: B+0x3C {:#010x} is not writeback {:#010x}", record.target + kReadPointerOffset, pointer),
                                ProgressKind::Fence,
                                0x8269BCA8,
                                span.id,
                                raised);
    }
    state->notify(raised);
    state->wakeWorker();
}

bool CompletionLedger::State::apply(std::unique_lock<std::mutex>& lock, std::uint64_t id, Raised& raised)
{
    for (;;)
    {
        auto* span = find(id);
        if (!span || !releasable(*span))
            return false;
        if (span->applied == span->records.size())
            return true;
        // The settle pass never takes an image: a take can hold the resolve for a later
        // write outside the ledger, and an old image must not land after the close.
        if (settling && span->records[span->applied].kind == ProgressKind::Resolve)
            return false;
        if (span->records[span->applied].skipped)
        {
            const auto skipped = span->records[span->applied];
            if (skipped.kind == ProgressKind::Resolve && skipped.sequence && skipped.flags != 1 && config.draws)
            {
                lock.unlock();
                try
                {
                    config.draws->GuestImageSkipped(skipped.sequence);
                }
                catch (...)
                {
                }
                lock.lock();
                span = find(id);
                if (!span || !releasable(*span))
                    return false;
            }
            span->stage = 0;
            ++span->applied;
            continue;
        }
        const auto index  = span->applied;
        const auto record = span->records[index];
        const auto failed = [&](std::uint32_t address)
        {
            unown(*span, index, std::format("guest_write_failed at {:#010x}", address), false, raised);
            return false;
        };
        switch (record.kind)
        {
            case ProgressKind::Resolve:
            {
                if (record.flags == 1)
                    break;
                // Teardown acquires this gate before the ledger lock. Drop the
                // ledger lock before acquiring it, then revalidate the span.
                lock.unlock();
                std::unique_lock writes(imageWrites);
                lock.lock();
                span = find(id);
                if (!span || !releasable(*span))
                    return false;
                lock.unlock();
                GuestImageTake               take;
                bool                         written = false;
                std::optional<std::uint64_t> writing;
                try
                {
                    if (config.draws)
                    {
                        imageDebt->Begin(record.sequence);
                        take = config.draws->TakeGuestImage(record.sequence);
                        // The holder keeps this image whatever the older writes below decide.
                        imageDebt->End(record.sequence, take.held);
                    }
                    for (const auto& [mark, image] : take.before)
                    {
                        writing = mark;
                        if (take.closing || !config.sink || !writeGuestImage(*config.sink, image))
                        {
                            if (!take.closing)
                            {
                                take.error = std::format("held_image_unwritten: op mark {}", mark);
                                imageDebt->Failed(mark);
                            }
                            take.image.reset();
                            take.held = false;
                            break;
                        }
                        config.draws->GuestImageWritten(mark);
                        imageDebt->Retire(mark);
                        writing.reset();
                    }
                    const auto& image = take.image;
                    written           = !take.closing && take.error.empty() &&
                                        (take.held || (image && image->physical == record.value && !image->bytes.empty() && config.sink && writeGuestImage(*config.sink, *image)));
                    if (written && !take.held && config.draws)
                        config.draws->GuestImageWritten(record.sequence);
                }
                catch (...)
                {
                    imageDebt->End(record.sequence, false);
                    if (writing)
                        imageDebt->Failed(*writing);
                    else if (config.draws)
                        imageDebt->Failed(record.sequence);
                    take = { std::nullopt, "guest_image_threw", false };
                }
                lock.lock();
                span = find(id);
                if (!span || !releasable(*span))
                    return false;
                if (take.closing)
                    return false;
                if (!written)
                {
                    unown(*span, index, take.error.empty() ? "resolve_readback_failed" : "resolve_readback_failed: " + take.error, false, raised);
                    return false;
                }
                break;
            }
            case ProgressKind::Fence:
                // The cursor lands before the fence, as the emitter's two packets do.
                if (!write(record.target + kCursorOffset, record.extra))
                    return failed(record.target + kCursorOffset);
                if (!write(record.target + kFenceOffset, record.value))
                    return failed(record.target + kFenceOffset);
                stats.lastReleasedFence = record.value;
                stats.fenceReleased     = true;
#if REREVVED_DEVELOPER
                span->trace.written = now();
#endif
                break;
            case ProgressKind::ScratchWrite:
                if (!write(record.target, record.value))
                    return failed(record.target);
                break;
            case ProgressKind::GpuWait:
            {
                const auto word = config.sink ? config.sink->ReadPhysical(record.target) : std::nullopt;
                if (!word)
                {
                    unown(*span, index, std::format("wait_unreadable at {:#010x}", record.target), false, raised);
                    return false;
                }
                if (*word != record.value)
                    return false;
                break;
            }
            case ProgressKind::Callback:
            {
                const auto scratch = record.target;
                if (settling && (record.flags & 2) && span->stage < 2)
                    return false;
                if (span->stage == 0)
                {
                    // SCRATCH_REG4/5 then SCRATCH_REG0, the order 0x8269BF40 writes them.
                    if (record.flags & 2)
                    {
                        if (!write(scratch + kScratchCallbackOffset, record.value))
                            return failed(scratch + kScratchCallbackOffset);
                        if (!write(scratch + kScratchParameterOffset, record.extra))
                            return failed(scratch + kScratchParameterOffset);
                        if (!write(scratch + kScratchMaskOffset, record.mask))
                            return failed(scratch + kScratchMaskOffset);
                    }
                    span->stage = 1;
                }
                if (span->stage == 1)
                {
                    if (record.flags & 2)
                    {
                        lock.unlock();
                        const auto result = config.sink ? config.sink->RaiseCallbackInterrupt(kCallbackCpu) : InterruptResult::Stopped;
                        lock.lock();
                        span = find(id);
                        if (!span || !releasable(*span) || result != InterruptResult::Raised)
                            return false;
                        ++stats.callbacksReleased;
                        stats.lastCallback = record.value;
                    }
                    span->stage = 2;
                }
                if (record.flags & 4)
                {
                    const auto pendingMask = config.sink ? config.sink->ReadPhysical(scratch + kScratchMaskOffset) : std::nullopt;
                    if (!pendingMask)
                    {
                        unown(*span, index, std::format("wait_unreadable at {:#010x}", scratch + kScratchMaskOffset), false, raised);
                        return false;
                    }
                    if (*pendingMask != 0)
                        return false;
                    if (!write(scratch + kScratchCallbackOffset, kRetiredCallback))
                        return failed(scratch + kScratchCallbackOffset);
                }
                span->stage = 0;
                break;
            }
            case ProgressKind::Barrier:
                break;
            default:
                break;
        }
        ++span->applied;
    }
}

bool CompletionLedger::Pump()
{
    if (state->trySkipPass())
        return false;
    std::lock_guard serialized(state->pumping);
    state->pumpOwner.store(std::this_thread::get_id(), std::memory_order_release);

    struct Owner
    {
        State& state;

        ~Owner()
        {
            state.pumpOwner.store({}, std::memory_order_release);
        }
    } owner{ *state };

    return PumpPass(false, nullptr);
}

// `held` is the ledger lock the settle pass already owns; it is never released there.
bool CompletionLedger::PumpPass(bool settling, std::unique_lock<std::mutex>* held)
{
    State::Raised raised;
    bool          released = false;
#if REREVVED_DEVELOPER
    const auto passStart = State::now();
    if (!settling)
        if (const auto previous = state->lastPassEnd.load(std::memory_order_relaxed))
            guest_d3d::CountFenceSleep(state->lastReason.load(std::memory_order_relaxed), state->lastEarlier.load(std::memory_order_relaxed), guest_d3d::FenceWaitOverlap(previous, passStart));
    bool                                hostWait = false;
    guest_d3d::FenceBlock               reason   = guest_d3d::FenceBlock::State;
    bool                                earlier  = false;
    std::array<State::ReleasedTrace, 8> traces;
    std::size_t                         traceCount = 0;
#endif
    const bool    idleSkip   = state->config.pumpIdleSkip && !settling && !held;
    bool          idleOnHost = false;
    std::uint64_t idleTarget = 0, idleChange = 0;
    if (idleSkip)
        state->setIdle(false, 0, 0);
    {
        std::unique_lock<std::mutex> owned(state->mutex, std::defer_lock);
        if (!held)
            owned.lock();
        auto&      lock = held ? *held : owned;
        State::Tag tag(*state, LedgerSite::Pump);
        if (idleSkip)
            idleChange = state->change.load(std::memory_order_acquire);

        struct SettlingFlag
        {
            State& state;

            ~SettlingFlag()
            {
                state.settling = false;
            }
        } settlingFlag{ *state };

        state->settling = settling;
        while (!state->spans.empty() && state->releasable(state->spans.front()))
        {
            auto* span = &state->spans.front();
            if (!span->writePointer && state->replayPointer && state->writeback)
            {
                if (!state->write(state->writeback, state->replayPointer->pointer) &&
                    !state->unown(*span, span->records.size(), std::format("guest_write_failed at {:#010x}", state->writeback), false, raised))
                    break;
                state->replayPointer.reset();
            }
            if ((!span->writePointer && !span->sealed) || span->pending || !span->unowned.empty() || !state->writeback)
                break;
#if REREVVED_DEVELOPER
            if (!span->trace.front)
                span->trace.front = State::now();
#endif
            const auto id = span->id;
            if (span->lastAdmitted)
            {
                auto* draws = state->config.draws;
                if (!span->flushed)
                {
                    if (settling)
                        break;
                    if (!draws)
                    {
                        if (state->unown(*span, state->admittedRecord(*span), "no_draw_completion", false, raised))
                            span->lastAdmitted = 0;
                        break;
                    }
                    const auto    last = span->lastAdmitted;
                    DrawFlush     flush;
                    std::uint64_t submitted = 0;
                    lock.unlock();
                    try
                    {
                        flush = draws->FlushThrough(last);
                        if (!flush.fence && !flush.retry && state->censusing())
                            submitted = draws->LastSubmitted();
                    }
                    catch (...)
                    {
                        flush = { 0, false, "draw_flush_threw" };
                    }
                    lock.lock();
                    span = state->find(id);
                    if (!span || !state->releasable(*span))
                        break;
                    if (!flush.fence && flush.retry)
                    {
                        span->flushWait = flush.error;
                        break;
                    }
                    if (!flush.fence)
                    {
                        if (state->unown(*span, state->admittedRecord(*span), "draw_flush_failed: " + flush.error, false, raised))
                        {
                            span->flushWait.clear();
                            span->hostTarget = submitted;
                            span->flushed    = true;
                        }
                        break;
                    }
                    span->flushWait.clear();
                    span->hostTarget = flush.fence;
                    span->flushed    = true;
#if REREVVED_DEVELOPER
                    span->trace.flushed = State::now();
#endif
                }
                if (state->completedGated() < span->hostTarget)
                {
#if REREVVED_DEVELOPER
                    span->trace.lastIncomplete = State::now();
                    state->skipIncomplete.store(0, std::memory_order_relaxed);
                    hostWait = true;
#endif
                    idleOnHost = true;
                    idleTarget = span->hostTarget;
                    break;
                }
#if REREVVED_DEVELOPER
                const auto polled = state->skipIncomplete.exchange(0, std::memory_order_relaxed);
                if (!span->trace.seen)
                {
                    span->trace.lastIncomplete = std::max(span->trace.lastIncomplete, polled);
                    span->trace.seen           = State::now();
                }
#endif
            }
            if (!state->apply(lock, id, raised))
                break;
            span = state->find(id);
            if (!span || !state->releasable(*span) || !state->writeback)
                break;
            if (span->writePointer && !state->write(state->writeback, *span->writePointer) &&
                !state->unown(*span, span->records.size(), std::format("guest_write_failed at {:#010x}", state->writeback), false, raised))
                break;
#if REREVVED_DEVELOPER
            if (traceCount < traces.size() && span->trace.fenceAt)
                traces[traceCount++] = { span->trace, span->hostTarget, span->lastAdmitted != 0 };
#endif
            ++state->stats.spansReleased;
            if (span->partial)
                ++state->stats.partialSpans;
            if (state->replayPointer && state->replayPointer->order < span->kickOrder)
                state->replayPointer.reset();
            if (!state->liveRuns.empty())
                state->liveRuns.erase(state->liveRuns.lower_bound(State::runKey(span->id, 0)), state->liveRuns.lower_bound(State::runKey(span->id + 1, 0)));
            state->spans.pop_front();
            released = true;
        }
#if REREVVED_DEVELOPER
        if (!state->spans.empty())
            reason = state->blockReason(state->spans.front(), hostWait, earlier);
#endif
    }
    if (idleSkip && idleOnHost && !released && state->config.draws && !state->censusing())
        state->setIdle(true, idleTarget, idleChange);
    if (settling)
        return released;
#if REREVVED_DEVELOPER
    // Outside the ledger lock: the source's stamps sit behind its own mutex.
    for (std::size_t i = 0; i < traceCount; ++i)
        state->noteFenceSpan(traces[i]);
#endif
    state->notify(raised);
#if REREVVED_DEVELOPER
    const auto passEnd = State::now();
    guest_d3d::CountFencePumpBusy(guest_d3d::FenceWaitOverlap(passStart, passEnd));
    guest_d3d::CountFenceBlock(reason, earlier, guest_d3d::FenceWaitOpen());
    state->lastPassEnd.store(passEnd, std::memory_order_relaxed);
    state->lastReason.store(reason, std::memory_order_relaxed);
    state->lastEarlier.store(earlier, std::memory_order_relaxed);
#endif
    return released;
}

#if REREVVED_DEVELOPER
void CompletionLedger::State::noteFenceSpan(const ReleasedTrace& span) const
{
    const auto& trace = span.trace;
    if (!trace.fenceAt || !trace.written)
        return;
    guest_d3d::FenceSpanLegs out;
    HostStamps               stamps;
    out.draws = span.draws;
    if (out.draws && config.draws && span.hostTarget)
        out.stamped = config.draws->HostStampsFor(span.hostTarget, stamps);
    auto       boundary = trace.fenceAt;
    const auto step     = [&](guest_d3d::FenceLeg leg, std::uint64_t at)
    {
        if (at > boundary)
        {
            out.legs[static_cast<std::size_t>(leg)] = at - boundary;
            boundary                                = at;
        }
    };
    step(guest_d3d::FenceLeg::IssueKick, trace.closed);
    step(guest_d3d::FenceLeg::KickFront, trace.front);
    step(guest_d3d::FenceLeg::FrontFlush, trace.flushed);
    step(guest_d3d::FenceLeg::FlushRecord, stamps.recorded);
    step(guest_d3d::FenceLeg::RecordReach, stamps.reached);
    step(guest_d3d::FenceLeg::ReachRetire, stamps.retired);
    step(guest_d3d::FenceLeg::RetireObserve, stamps.observed);
    step(guest_d3d::FenceLeg::ObserveWrite, trace.written);
    out.total = trace.written > trace.fenceAt ? trace.written - trace.fenceAt : 0;
    if (trace.seen > trace.lastIncomplete && trace.lastIncomplete)
        out.pollBracket = trace.seen - trace.lastIncomplete;
    guest_d3d::CountFenceSpan(out);
}

guest_d3d::FenceBlock CompletionLedger::State::blockReason(const Span& front, bool hostWait, bool& earlier) const
{
    using guest_d3d::FenceBlock;
    earlier = false;
    if (stats.fenceRequested)
        for (std::size_t back = 1; back <= fenceSpanCount; ++back)
        {
            const auto& entry = fenceSpans[(fenceSpanNext + fenceSpans.size() - back) % fenceSpans.size()];
            if (entry.first == stats.requestedFence)
            {
                earlier = entry.second > front.id;
                break;
            }
        }
    if (!front.writePointer && !front.sealed)
        return front.deferred ? FenceBlock::ReplayKick : FenceBlock::NotClosed;
    if (front.pending)
        return FenceBlock::Pending;
    if (!releasable(front) || !front.unowned.empty() || !writeback)
        return FenceBlock::State;
    if (front.lastAdmitted && !front.flushed)
        return front.flushWait.empty() ? FenceBlock::State : FenceBlock::FlushRetry;
    if (hostWait)
        return FenceBlock::Host;
    if (front.applied < front.records.size())
        switch (front.records[front.applied].kind)
        {
            case ProgressKind::Callback:
                return FenceBlock::ApplyCallback;
            case ProgressKind::GpuWait:
                return FenceBlock::ApplyGpuWait;
            default:
                return FenceBlock::ApplyOther;
        }
    return FenceBlock::State;
}
#endif

void CompletionLedger::BeginClose()
{
    State::Raised raised;
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::BeginClose);
        state->sealRuns(raised);
        state->closing = true;
    }
    if (raised)
        state->notify(raised);
}

void CompletionLedger::Close()
{
    State::Raised raised;
    {
        std::lock_guard writes(state->imageWrites);
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::Close);
        state->sealRuns(raised);
        if (!state->closed)
        {
            state->stats.finalAbandoned = state->unapplied();
            state->stats.closedFinal    = true;
        }
        state->closed = true;
        state->runsDeadThrough.store(~std::uint64_t{ 0 }, std::memory_order_release);
    }
    if (raised)
        state->notify(raised);
}

bool CompletionLedger::WithImageWrites(const std::function<void(const GuestImageWriter&)>& body)
{
    std::lock_guard writes(state->imageWrites);
    {
        std::lock_guard lock(state->mutex);
        State::Tag      tag(*state, LedgerSite::WithImageWrites);
        if (state->closed)
            return false;
    }
    body([&](const guest_d3d::GuestResolveImage& image)
         {
             return state->config.sink && !image.bytes.empty() && writeGuestImage(*state->config.sink, image);
         });
    return true;
}

LedgerSnapshot CompletionLedger::Snapshot() const
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::Snapshot);
    return SnapshotLocked(true);
}

void CompletionLedger::WithPollGate(const std::function<void()>& body) const
{
    if (!state->config.pumpIdleSkip)
    {
        body();
        return;
    }
    const auto gate = state->lockGate();
    body();
}

std::uint64_t CompletionLedger::PollGateWaits() const noexcept
{
    return state->pollGateWaits.load(std::memory_order_relaxed);
}

std::uint64_t CompletionLedger::IdleTagBumps() const noexcept
{
    return state->tagBumps.load(std::memory_order_relaxed);
}

std::uint64_t CompletionLedger::BeginContended() const noexcept
{
    return state->beginContended.load(std::memory_order_relaxed);
}

std::optional<LedgerSnapshot> CompletionLedger::TrySnapshot() const
{
    std::unique_lock lock(state->mutex, std::try_to_lock);
    if (!lock.owns_lock())
        return std::nullopt;
    State::Tag tag(*state, LedgerSite::TrySnapshot);
    return SnapshotLocked(false);
}

LedgerSnapshot CompletionLedger::SnapshotLocked(bool readCompletion) const
{
    auto snapshot = state->stats;
    if (state->config.pumpIdleSkip)
        snapshot.pumpPassesSkipped = state->pumpSkipped.load(std::memory_order_relaxed);
    if (state->config.beginContention)
    {
        snapshot.beginContended = state->beginContended.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < kLedgerSiteCount; ++i)
        {
            snapshot.beginContendedBySite[i] = state->beginContendedBy[i].load(std::memory_order_relaxed);
            snapshot.beginWaitNsBySite[i]    = state->beginWaitNs[i].load(std::memory_order_relaxed);
        }
    }
    snapshot.writebackPointer = state->writeback;
    if (state->failure)
        snapshot.failure = state->failure->detail;
    if (state->spans.empty())
        return snapshot;
    const auto& span = state->spans.front();
    if (!span.writePointer && span.records.empty())
        return snapshot;
    snapshot.pending      = true;
    snapshot.oldestSpan   = span.id;
    snapshot.oldestClosed = span.writePointer.has_value() || span.sealed;
    snapshot.writePointer = span.writePointer.value_or(0);
    snapshot.unowned      = span.unowned;
    snapshot.hostTarget   = span.hostTarget;
    if (readCompletion && state->config.draws)
        snapshot.hostCompleted = state->completedGated();
    const bool idleRun = state->openRun && state->openRun->span == span.id && !state->openRun->released &&
                         state->openRun->settled == (state->openRun->word.load(std::memory_order_acquire) >> 2);
    if (!span.unowned.empty() && span.unownedRecord < span.records.size())
        snapshot.oldestRecord = describe(span.records[span.unownedRecord]);
    else if (span.pending > (idleRun ? 1U : 0U))
    {
        const auto                                  holding = std::find_if(span.records.begin(), span.records.end(), [&](const Record& record)
                                                                           {
                                              return record.pending && !(idleRun && &record == &span.records[state->openRun->index]);
                                                                           });
        const std::pair<std::uint64_t, std::size_t> key{ span.id, static_cast<std::size_t>(holding - span.records.begin()) };
        const bool                                  copying = std::any_of(state->openResolves.begin(), state->openResolves.end(), [&](const auto& open)
                                                                          {
                                             return open.second == key;
                                                                          });
        if (holding != span.records.end())
        {
            const auto owed       = holding->kind == ProgressKind::Draw ? state->runOwed(key.first, key.second) : std::nullopt;
            snapshot.oldestRecord = describe(*holding) + (owed                                  ? std::format(" awaiting {} of {} run draw verdicts", owed->first, owed->second)
                                                          : holding->kind == ProgressKind::Draw ? " awaiting its verdict"
                                                          : copying                             ? " awaiting its copy words"
                                                                                                : " awaiting its VdSwap");
        }
    }
    else if (span.deferred && !span.writePointer)
        snapshot.oldestRecord = std::format("awaiting worker submit {:#010x}", *span.deferred);
    else if (!span.writePointer && !span.sealed)
        snapshot.oldestRecord = "awaiting CP_RB_WPTR kick";
    else if (!state->writeback)
        snapshot.oldestRecord = "awaiting writeback registration";
    else if (!span.flushWait.empty())
        snapshot.oldestRecord = "awaiting draw flush: " + span.flushWait;
    else if (readCompletion && span.lastAdmitted && snapshot.hostCompleted < span.hostTarget)
        snapshot.oldestRecord = "host fence";
    else if (span.applied < span.records.size())
        snapshot.oldestRecord = describe(span.records[span.applied]);
    return snapshot;
}

LedgerOutstanding CompletionLedger::Outstanding() const
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::Outstanding);
    return OutstandingLocked(state->imageDebt->Held(), false);
}

std::optional<LedgerOutstanding> CompletionLedger::TryOutstanding() const
{
    std::unique_lock lock(state->mutex, std::try_to_lock);
    if (!lock.owns_lock())
        return std::nullopt;
    State::Tag tag(*state, LedgerSite::TryOutstanding);
    // A poll of the source in progress is as busy as the ledger lock: never wait for it.
    std::unique_lock<std::mutex> gate(state->pollGate, std::defer_lock);
    if (state->config.pumpIdleSkip && !gate.try_lock())
        return std::nullopt;
    // The debt mutex is taken under the ledger lock, as unapplied() takes it; it may be held by
    // a thread that is suspended, so this one only tries.
    const auto images = state->imageDebt->TryHeld();
    if (!images)
        return std::nullopt;
    return OutstandingLocked(*images, true);
}

LedgerOutstanding CompletionLedger::OutstandingLocked(std::uint64_t images, bool gateHeld) const
{
    LedgerOutstanding out;
    out.tally = state->unapplied(images);
    for (const auto& span : state->spans)
        out.tally.spans += !span.writePointer && span.records.empty() && span.deferred.has_value();
    if (state->failure)
    {
        out.blocking = "ledger failed: " + state->failure->detail;
        return out;
    }
    if (out.tally.empty())
        return out;
    const auto owed = std::find_if(state->spans.begin(), state->spans.end(), [](const Span& span)
                                   {
                                       return span.writePointer || !span.records.empty() || span.deferred;
                                   });
    if (owed != state->spans.end())
    {
        const auto& span = *owed;
        {
            const bool idleRun = state->openRun && state->openRun->span == span.id && !state->openRun->released &&
                                 state->openRun->settled == (state->openRun->word.load(std::memory_order_acquire) >> 2);
            if (!span.unowned.empty())
                out.blocking = "unowned record: " + span.unowned;
            else if (span.pending > (idleRun ? 1U : 0U))
            {
                const auto                                  holding = std::find_if(span.records.begin(), span.records.end(), [&](const Record& record)
                                                                                   {
                                                      return record.pending && !(idleRun && &record == &span.records[state->openRun->index]);
                                                                                   });
                const std::pair<std::uint64_t, std::size_t> key{ span.id, static_cast<std::size_t>(holding - span.records.begin()) };
                const bool                                  copying = std::any_of(state->openResolves.begin(), state->openResolves.end(), [&](const auto& open)
                                                                                  {
                                                     return open.second == key;
                                                                                  });
                if (holding != span.records.end() && holding->kind == ProgressKind::Draw)
                {
                    const auto owed = state->runOwed(key.first, key.second);
                    out.blocking    = owed ? std::format("awaiting {} of {} run draw verdicts", owed->first, owed->second) : "awaiting draw verdict";
                }
                else
                    out.blocking = copying ? "awaiting guest copy words" : "awaiting VdSwap";
            }
            else if (span.deferred && !span.writePointer)
                out.blocking = "awaiting worker submit";
            else if (!span.writePointer && !span.sealed)
                out.blocking = "awaiting guest kick";
            else if (!state->writeback)
                out.blocking = "awaiting writeback registration";
            else if (!span.flushWait.empty())
                out.blocking = "awaiting draw flush: " + span.flushWait;
            else if (span.lastAdmitted && state->config.draws && state->completedGated(gateHeld) < span.hostTarget)
                out.blocking = "awaiting host fence";
            else if (span.applied < span.records.size())
            {
                switch (span.records[span.applied].kind)
                {
                    case ProgressKind::Callback:
                        out.blocking = "awaiting callback acknowledgement";
                        break;
                    case ProgressKind::GpuWait:
                        out.blocking = "awaiting guest wait word";
                        break;
                    default:
                        out.blocking = "applying " + describe(span.records[span.applied]);
                        break;
                }
            }
        }
    }
    if (out.blocking.empty())
    {
        if (out.tally.images)
        {
            out.blocking   = "held image";
            out.imagesOnly = out.tally.guestWorkEmpty();
        }
        else if (out.tally.replays)
            out.blocking = "awaiting worker submit";
        else if (out.tally.held)
            out.blocking = "held side-buffer record";
        else
            out.blocking = "unapplied records";
    }
    return out;
}

bool CompletionLedger::AwaitingWritebackRegistration() const
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::AwaitingWritebackRegistration);
    if (state->writeback || state->spans.empty())
        return false;
    const auto& span = state->spans.front();
    return (span.writePointer || span.sealed) && !span.pending && span.unowned.empty() && state->releasable(span);
}

std::optional<std::string> CompletionLedger::Failure() const
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::Failure);
    if (!state->failure)
        return std::nullopt;
    return state->failure->detail;
}

std::vector<CensusForm> CompletionLedger::Census() const
{
    std::lock_guard lock(state->mutex);
    State::Tag      tag(*state, LedgerSite::Census);
    return state->census;
}

} // namespace rerevved::gpu::completion
