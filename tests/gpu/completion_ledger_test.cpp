#include "gpu/completion/completion_ledger.h"

#include "gpu/diagnostics/wait_windows.h"
#include "gpu/guest_d3d/ring_stubs.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <format>
#include <functional>
#include <future>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace rerevved::gpu::completion;
using rerevved::gpu::guest_d3d::NativeDrawHook;
using rerevved::gpu::guest_d3d::NativeDrawMode;
using rerevved::gpu::guest_d3d::NativeDrawReason;

namespace
{

constexpr std::uint32_t kBlock     = 0x1FC9C000; // physical B
constexpr std::uint32_t kWriteback = kBlock + kReadPointerOffset;
constexpr std::uint32_t kScratch   = 0x1FC9B000; // physical S2
constexpr std::uint32_t kFlip      = kScratch + kScratchFlipOffset;
constexpr std::uint32_t kCallback  = 0x826A3FB8;
constexpr std::uint32_t kCaller    = 0x82303E40;

using Write = std::pair<std::uint32_t, std::uint32_t>;

// Guest memory as words; every ledger store is logged in order.
struct FakeSink final : IGuestProgressSink
{
    std::mutex                             mutex;
    std::map<std::uint32_t, std::uint32_t> words;
    std::vector<Write>                     writes;
    std::vector<std::uint32_t>             interrupts;
    std::function<void(FakeSink&)>         handler; // the guest's source-1 handler
    std::function<void()>                  raising; // runs before the handler, unlocked
    std::function<void()>                  copying;
    std::optional<InterruptResult>         forcedResult;       // the interrupt is not delivered; the handler does not run
    std::optional<std::uint32_t>           failImageAt;        // WriteGuestImage fails at this address
    std::optional<std::uint32_t>           throwImageAt;       // WriteGuestImage throws at this address
    bool                                   failWrites = false; // WritePhysical fails and logs nothing
    std::vector<std::vector<std::uint8_t>> imageBytes;         // the bytes of every image write

    bool WriteGuestImage(std::uint32_t address, std::span<const std::uint8_t> bytes) override
    {
        if (copying)
            copying();
        if (throwImageAt == address)
            throw std::runtime_error("fixture_image_write_threw");
        if (failImageAt == address)
            return false;
        imageBytes.emplace_back(bytes.begin(), bytes.end());
        return WritePhysical(address, static_cast<std::uint32_t>(bytes.size()));
    }

    bool WritePhysical(std::uint32_t address, std::uint32_t value) override
    {
        std::lock_guard lock(mutex);
        if (failWrites)
            return false;
        words[address] = value;
        writes.emplace_back(address, value);
        return true;
    }

    std::optional<std::uint32_t> ReadPhysical(std::uint32_t address) override
    {
        std::lock_guard lock(mutex);
        const auto      found = words.find(address);
        return found == words.end() ? 0 : found->second;
    }

    InterruptResult RaiseCallbackInterrupt(std::uint32_t cpu) override
    {
        if (raising)
            raising();
        std::lock_guard lock(mutex);
        interrupts.push_back(cpu);
        if (forcedResult)
            return *forcedResult;
        if (handler)
            handler(*this);
        return InterruptResult::Raised;
    }

    std::vector<Write> Writes()
    {
        std::lock_guard lock(mutex);
        return writes;
    }

    void Set(std::uint32_t address, std::uint32_t value)
    {
        std::lock_guard lock(mutex);
        words[address] = value;
    }
};

// The guest handler 0x8269B450 clears its CPU's bit in S2+0.
void clearCpuBit(FakeSink& sink)
{
    sink.words[kScratch + kScratchMaskOffset] &= ~(1U << kCallbackCpu);
}

struct FakeDraws final : IDrawCompletion
{
    std::optional<rerevved::gpu::guest_d3d::GuestResolveImage> image;
    // Images by op mark; a take of a listed mark ignores `image`.
    std::map<std::uint64_t, rerevved::gpu::guest_d3d::GuestResolveImage> images;
    std::string                                                          imageError;
    bool                                                                 closing = false;
    std::vector<std::uint64_t>                                           taken, discarded, written;
    // Marks the source holds unencoded, and older held images a take writes first.
    std::vector<std::uint64_t>                                                                                  holds;
    std::map<std::uint64_t, std::vector<std::pair<std::uint64_t, rerevved::gpu::guest_d3d::GuestResolveImage>>> before;
    // The debt the ledger bound, which a test retires from as the holder would.
    std::shared_ptr<GuestImageDebt> debt;
    // Held marks the holder had already dropped when the ledger's take reached it.
    std::vector<std::uint64_t> droppedAtTake;

    void BindGuestImageDebt(std::shared_ptr<GuestImageDebt> bound) override
    {
        debt = std::move(bound);
    }

    GuestImageTake TakeGuestImage(std::uint64_t opMark) override
    {
        taken.push_back(opMark);
        if (closing)
        {
            GuestImageTake closed{ std::nullopt, {}, true };
            if (const auto found = before.find(opMark); found != before.end())
                closed.before = found->second;
            return closed;
        }
        if (std::ranges::find(holds, opMark) != holds.end())
        {
            GuestImageTake held{ std::nullopt, {}, false, true };
            if (const auto found = before.find(opMark); found != before.end())
                held.before = found->second;
            if (std::ranges::find(droppedAtTake, opMark) != droppedAtTake.end() && debt)
                debt->Retire(opMark);
            return held;
        }
        GuestImageTake take;
        if (const auto found = images.find(opMark); found != images.end())
            take = { found->second, {}, false };
        else
            take = { std::exchange(image, std::nullopt), imageError, false };
        if (const auto found = before.find(opMark); found != before.end())
            take.before = found->second;
        return take;
    }

    void DiscardGuestImagesThrough(std::uint64_t opMark) override
    {
        discarded.push_back(opMark);
    }

    void GuestImageWritten(std::uint64_t opMark) override
    {
        written.push_back(opMark);
    }

    std::vector<std::uint64_t> skipped;
    std::uint64_t              submitted = 0;

    void GuestImageSkipped(std::uint64_t opMark) override
    {
        skipped.push_back(opMark);
    }

    std::uint64_t LastSubmitted() const override
    {
        return submitted;
    }

    // Runs under the ledger lock as each guest write starts.
    std::function<void()> writing;

    void HostWriting(std::uint32_t, std::uint32_t) noexcept override
    {
        if (writing)
            writing();
    }

    std::vector<std::uint64_t> flushed;
    std::uint64_t              next = 0, completed = 0;
    bool                       refuse  = false;
    int                        retries = 0; // flushes answered "not yet" first

    DrawFlush FlushThrough(std::uint64_t sequence) override
    {
        if (refuse)
            return { 0, false, "fixture_flush_refused" };
        if (retries > 0)
        {
            --retries;
            return { 0, true, "fixture_not_recorded" };
        }
        flushed.push_back(sequence);
        return { ++next, false, {} };
    }

    bool throwCompleted = false;
    // While set, Completed() reports it was entered and waits for release, so a caller
    // inside the ledger keeps the ledger mutex.
    std::atomic<bool>         holdCompleted{ false };
    mutable std::atomic<bool> inCompleted{ false };

    // Models the source's try-locked poll: a Completed() that overlaps another one returns
    // `staleValue`; a parked poll returns `parkedReturn` when it resumes.
    bool                         modelSourceLock = false;
    std::uint64_t                staleValue      = 0;
    std::optional<std::uint64_t> parkedReturn;
    mutable std::atomic<bool>    sourcePolling{ false };

    std::uint64_t Completed() const override
    {
        struct Poll
        {
            const FakeDraws& draws;
            bool             owner;

            ~Poll()
            {
                if (owner)
                    draws.sourcePolling.store(false);
            }
        } poll{ *this, false };

        if (modelSourceLock)
        {
            if (sourcePolling.exchange(true))
                return staleValue;
            poll.owner = true;
        }
        if (holdCompleted.load())
        {
            inCompleted.store(true);
            while (holdCompleted.load())
                std::this_thread::yield();
            if (parkedReturn)
                return *parkedReturn;
        }
        if (throwCompleted)
            throw std::runtime_error("fixture_completed_threw");
        return completed;
    }

#if REREVVED_DEVELOPER
    // The host legs a completed target reports: recorded 2 ms ahead of now, then
    // 3 ms to reach, 1 ms to retire.
    bool stamped = false;

    bool HostStampsFor(std::uint64_t, HostStamps& out) const override
    {
        if (!stamped)
            return false;
        out.recorded = rerevved::gpu::diagnostics::WaitWindows::Now() + 2'000'000;
        out.reached  = out.recorded + 3'000'000;
        out.retired  = out.reached + 1'000'000;
        return true;
    }
#endif
};

struct Harness
{
    FakeSink                   sink;
    FakeDraws                  draws;
    std::vector<LedgerFailure> failures;
    std::vector<LedgerFailure> censused;  // census reports, one per new form
    int                        wakes = 0; // completion-thread wakes the ledger asked for
    CompletionLedger           ledger;

    explicit Harness(NativeDrawMode mode = NativeDrawMode::Strict, bool withDraws = true, bool reservedDrawSlot = false, bool beginContention = false, bool pumpIdleSkip = false)
    : ledger(LedgerConfig{ mode, &sink, withDraws ? &draws : nullptr, [this](const LedgerFailure& failure)
                           {
                               failures.push_back(failure);
                           },
                           [this](const LedgerFailure& failure)
                           {
                               censused.push_back(failure);
                           },
                           [this]
                           {
                               ++wakes;
                           },
                           reservedDrawSlot,
                           beginContention,
                           pumpIdleSkip })
    {
        ledger.BeginRingEpoch();
        ledger.RegisterWriteback(kWriteback);
    }
};

// A persistent thread standing in for the tile-replay worker, so its id stays
// distinct from the recording thread. Run blocks until the task finished.
class Worker
{
public:
    Worker()
    : thread([this]
             {
                 loop();
             })
    {
    }

    ~Worker()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_all();
        thread.join();
    }

    void Run(std::function<void()> work)
    {
        std::unique_lock lock(mutex);
        task = std::move(work);
        changed.notify_all();
        changed.wait(lock, [&]
                     {
                         return !task;
                     });
    }

    // Run, but give up waiting after `limit`; the task still finishes later.
    bool RunWithin(std::function<void()> work, std::chrono::milliseconds limit)
    {
        std::unique_lock lock(mutex);
        task = std::move(work);
        changed.notify_all();
        return changed.wait_for(lock, limit, [&]
                                {
                                    return !task;
                                });
    }

    // The 0x826AB890 submit and the 0x8269B900 kick that follows it.
    void Submit(CompletionLedger& ledger, std::uint32_t physical, std::uint32_t dwords, std::uint32_t writePointer)
    {
        Run([&]
            {
                ledger.ReplaySubmit(physical, dwords, 0x826AB890);
                ledger.Kick(writePointer);
            });
    }

private:
    void loop()
    {
        std::unique_lock lock(mutex);
        for (;;)
        {
            changed.wait(lock, [&]
                         {
                             return stopping || task;
                         });
            if (!task)
                return;
            task();
            task = nullptr;
            changed.notify_all();
        }
    }

    std::mutex              mutex;
    std::condition_variable changed;
    std::function<void()>   task;
    bool                    stopping = false;
    std::thread             thread;
};

constexpr std::uint32_t kTile0      = 0x00110000; // tiled segments
constexpr std::uint32_t kTile1      = 0x00120000;
constexpr std::uint32_t kEndFence   = 0x00130000; // EndTiling's fence side buffer
constexpr std::uint32_t kNextFrame  = 0x00140000; // a main segment deferred after it
constexpr std::uint32_t kWorkerKick = 0x826AC020;
constexpr std::uint32_t kSideBuffer = 0x00150000; // the 0x826AC32C worker-kick callback buffer
constexpr std::uint32_t kCoher      = 0x00160000; // EndTiling's COHER buffer

// The values written to RPTR, in order.
std::vector<std::uint32_t> readPointers(FakeSink& sink)
{
    std::vector<std::uint32_t> values;
    for (const auto& [address, value] : sink.Writes())
        if (address == kWriteback)
            values.push_back(value);
    return values;
}

// EndTiling's 0x826AC32C callback for the newest list, its buffer submitted
// directly by 0x8269BD98 while the worker is idle: the worker may replay that list.
void startList(CompletionLedger& ledger, std::uint32_t buffer, std::uint32_t writePointer)
{
    ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, buffer);
    ledger.DirectSubmit(buffer, 0x20);
    ledger.Kick(writePointer);
}

std::string failureDetail(const std::vector<LedgerFailure>& failures)
{
    return failures.empty() ? std::string("none") : failures.front().detail;
}

void testWakeHook()
{
    int          wakes = 0;
    FakeSink     sink;
    LedgerConfig config;
    config.sink = &sink;
    config.wake = [&]
    {
        ++wakes;
    };
    CompletionLedger ledger(std::move(config));
    ledger.BeginRingEpoch();
    ledger.RegisterWriteback(kWriteback);
    const int registered = wakes;
    ledger.InvalidateState(0x8269BCA8);
    ledger.Fence(kBlock, 0x25, 0x00C0FFE1);
    UNSCOPED_INFO("a record that closes no span does not wake the completion thread");
    REQUIRE(wakes == registered);
    ledger.Kick(0x1F);
    UNSCOPED_INFO("the kick that closes a span wakes the completion thread once");
    REQUIRE(wakes == registered + 1);
    UNSCOPED_INFO("the span releases, and Pump does not wake itself");
    REQUIRE((ledger.Pump() && wakes == registered + 1));
}

void testHeldHostFence()
{
    Harness h;
    h.sink.handler = clearCpuBit;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(7, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.InvalidateState(0x8269BCA8);
    h.ledger.Fence(kBlock, 0x25, 0x00C0FFE1);
    h.ledger.Callback(kScratch, kCallback, 0x1234, 0, std::nullopt);
    h.ledger.Kick(0x1F);
    for (int i = 0; i < 3; ++i)
        h.ledger.Pump();
    UNSCOPED_INFO("a held host fence allows no guest write and no source-1 interrupt");
    REQUIRE((h.sink.Writes().empty() && h.sink.interrupts.empty()));
    UNSCOPED_INFO("the ledger flushes through the span's last admitted draw once");
    REQUIRE(h.draws.flushed == std::vector<std::uint64_t>{ 7 });

    h.draws.completed = 1;
    UNSCOPED_INFO("the span releases once its host fence completes");
    REQUIRE(h.ledger.Pump());
    const std::vector<Write> expected{
        { kBlock + kCursorOffset, 0x00C0FFE1 },
        { kBlock + kFenceOffset, 0x25 },
        { kScratch + kScratchCallbackOffset, kCallback },
        { kScratch + kScratchParameterOffset, 0x1234 },
        { kScratch + kScratchMaskOffset, kCallbackMask },
        { kScratch + kScratchCallbackOffset, kRetiredCallback },
        { kWriteback, 0x1F },
    };
    UNSCOPED_INFO("release writes B+4, B+0, the callback slot, retires it, and RPTR last with the raw WPTR");
    REQUIRE(h.sink.Writes() == expected);
    UNSCOPED_INFO("one source-1 interrupt on CPU 2");
    REQUIRE(h.sink.interrupts == std::vector<std::uint32_t>{ kCallbackCpu });
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("the snapshot reports the released fence and callback");
    REQUIRE((snapshot.spansReleased == 1 && snapshot.lastReleasedFence == 0x25 && snapshot.callbacksReleased == 1 && !snapshot.pending));
    UNSCOPED_INFO("an admitted span is not a failure");
    REQUIRE(h.failures.empty());
}

#if REREVVED_DEVELOPER
void testFenceSpanCounters()
{
    using namespace rerevved::gpu::guest_d3d;
    Harness h;
    h.sink.handler  = clearCpuBit;
    h.draws.stamped = true;
    (void)TakeFenceWaitCounts();
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(7, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.InvalidateState(0x8269BCA8);
    h.ledger.Fence(kBlock, 0x25, 0x00C0FFE1);
    h.ledger.Kick(0x1F);
    {
        const RingWaitScope wait(RingWaitKind::Fence, 0x1000, 0x826A4B9C, 0x25);
        for (int i = 0; i < 3; ++i)
            h.ledger.Pump();
    }
    h.ledger.Pump();
    h.draws.completed = 1;
    REQUIRE(h.ledger.Pump());
    const auto counts = TakeFenceWaitCounts();
    UNSCOPED_INFO("one fence span, with host legs, released");
    CHECK((counts.spans == 1 && counts.spansWithoutDraws == 0 && counts.spansUnstamped == 0 && counts.spanTotalNs > 0));
    UNSCOPED_INFO("the host legs are the source's stamps");
    CHECK((counts.legNs[static_cast<std::size_t>(FenceLeg::RecordReach)] == 3'000'000 && counts.legNs[static_cast<std::size_t>(FenceLeg::ReachRetire)] == 1'000'000));
    UNSCOPED_INFO("passes blocked on the host count only while a guest wait is open");
    CHECK((counts.blockPasses[0][static_cast<std::size_t>(FenceBlock::Host)] == 3 && counts.blockPasses[1][static_cast<std::size_t>(FenceBlock::Host)] == 0));
}

void testFenceSpanWithoutDraws()
{
    using namespace rerevved::gpu::guest_d3d;
    Harness h;
    h.sink.handler = clearCpuBit;
    (void)TakeFenceWaitCounts();
    h.ledger.Fence(kBlock, 0x27, 0x00C0FFE2);
    h.ledger.Kick(0x20);
    REQUIRE(h.ledger.Pump());
    const auto counts = TakeFenceWaitCounts();
    UNSCOPED_INFO("a span with no host work is counted apart and has no host legs");
    CHECK((counts.spans == 1 && counts.spansWithoutDraws == 1 && counts.legNs[static_cast<std::size_t>(FenceLeg::RecordReach)] == 0));
}
#endif

void testNoDrawSpanReleasesAtKick()
{
    Harness h;
    h.ledger.Fence(kBlock, 3, 0x40);
    for (int i = 0; i < 3; ++i)
    {
        UNSCOPED_INFO("an open span never releases");
        REQUIRE(!h.ledger.Pump());
    }
    UNSCOPED_INFO("nothing is written before the kick");
    REQUIRE(h.sink.Writes().empty());
    UNSCOPED_INFO("the debt view names the missing kick");
    REQUIRE(h.ledger.Snapshot().oldestRecord == "awaiting CP_RB_WPTR kick");
    h.ledger.Kick(0x16);
    UNSCOPED_INFO("the kick closes a no-draw span, which releases at once");
    REQUIRE(h.ledger.Pump());
    UNSCOPED_INFO("a no-draw span releases its fence and RPTR");
    REQUIRE(h.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x16 } });
    h.ledger.Kick(0x1A);
    UNSCOPED_INFO("a kick with no records still owes RPTR");
    REQUIRE((h.ledger.Pump() && h.sink.Writes().back() == Write{ kWriteback, 0x1A }));
    UNSCOPED_INFO("no host work is requested without admitted draws");
    REQUIRE(h.draws.flushed.empty());
}

void testUnownedSpan()
{
    for (const auto mode : { NativeDrawMode::Strict, NativeDrawMode::Skip })
    {
        Harness h(mode);
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Unmodeled(0x826A9CA8);
        h.ledger.Kick(0x10);
        h.ledger.Fence(kBlock, 5, 0x80);
        h.ledger.Kick(0x20);
        for (int i = 0; i < 3; ++i)
            h.ledger.Pump();
        UNSCOPED_INFO("an unowned span writes nothing, not even its earlier fence");
        REQUIRE(h.sink.Writes().empty());
        const auto snapshot = h.ledger.Snapshot();
        // A failed strict session ignores the later kick, so only skip mode closes the span.
        const bool closed = mode == NativeDrawMode::Skip ? snapshot.oldestClosed && snapshot.writePointer == 0x10 : !snapshot.oldestClosed;
        UNSCOPED_INFO("the debt view names the span, its WPTR and the unmodeled emitter: " + snapshot.unowned);
        REQUIRE((snapshot.pending && closed &&
                 snapshot.unowned == "unmodeled_emitter 0x826a9ca8" && snapshot.unmodeledEmitter == 0x826A9CA8 &&
                 snapshot.oldestRecord == "unmodeled at 0x826a9ca8"));
        if (mode == NativeDrawMode::Strict)
        {
            UNSCOPED_INFO("strict mode fails the session once at the unmodeled record");
            REQUIRE((h.failures.size() == 1 && h.failures[0].kind == ProgressKind::Unmodeled && h.failures[0].address == 0x826A9CA8 &&
                     h.ledger.Failure()));
        }
        else
        {
            UNSCOPED_INFO("skip mode only holds the span");
            REQUIRE((h.failures.empty() && !h.ledger.Failure()));
        }
    }
}

void testStrictDrawFailure()
{
    Harness h;
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    UNSCOPED_INFO("boot spans before the first draw release");
    REQUIRE(h.ledger.Pump());
    h.ledger.BeginDraw(NativeDrawHook::NonindexedUp, 0x82E3987C);
    h.ledger.FinishDraw(1, NativeDrawHook::NonindexedUp, 0x82E3987C, NativeDrawReason::NoNativeRoute);
    UNSCOPED_INFO("the first unsupported draw fails at once, naming hook and caller: " + (h.failures.empty() ? std::string() : h.failures[0].detail));
    REQUIRE((h.failures.size() == 1 && h.failures[0].detail == "draw nonindexed_up from 0x82e3987c: no_native_route" &&
             h.failures[0].kind == ProgressKind::Draw && h.failures[0].address == 0x82E3987C));
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Kick(0x20);
    const auto before = h.sink.Writes().size();
    UNSCOPED_INFO("a failed session releases nothing more");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().size() == before));

    Harness refused;
    refused.ledger.BeginDraw(NativeDrawHook::IndexedUp, 0x82303E90);
    refused.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, 0x82303E90, NativeDrawReason::NoNativeRoute, "gfx_blend_control 0x2201: 0x1");
    UNSCOPED_INFO("the failure names the family refusal: " + (refused.failures.empty() ? std::string() : refused.failures[0].detail));
    REQUIRE((refused.failures.size() == 1 && refused.failures[0].detail == "draw indexed_up from 0x82303e90: no_native_route; gfx_blend_control 0x2201: 0x1"));
}

void testSkipMode()
{
    Harness h(NativeDrawMode::Skip);
    h.ledger.BeginDraw(NativeDrawHook::NonindexedUp, kCaller);
    h.ledger.FinishDraw(1, NativeDrawHook::NonindexedUp, kCaller, NativeDrawReason::NoNativeRoute);
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    UNSCOPED_INFO("a raster-only skip releases");
    REQUIRE(h.ledger.Pump());
    UNSCOPED_INFO("the swap epoch that skipped a draw is labeled partial");
    REQUIRE(h.ledger.Swap(0x1F000000));
    UNSCOPED_INFO("a later epoch without skips is not partial");
    REQUIRE(!h.ledger.Swap(0x1F000000));
    auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("the partial span and its no_native_route skip are counted");
    REQUIRE((snapshot.partialSpans == 1 && snapshot.partialSwaps == 1 && snapshot.skipped[0] == 1 && h.failures.empty()));

    h.ledger.Resolve(0x82511000, 0x1E000000);
    h.ledger.FinishResolve(0, false, false, "resolve_form_unsupported");
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Kick(0x20);
    const auto before = h.sink.Writes().size();
    UNSCOPED_INFO("a skipped resolve to guest memory blocks its span");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().size() == before));
    snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("skip mode names the blocking resolve without failing");
    REQUIRE((snapshot.unowned == "resolve_form_unsupported" && h.failures.empty()));

    for (const auto reason : { NativeDrawReason::AutomaticIndex, NativeDrawReason::NestingMismatch, NativeDrawReason::StateUnreadable, NativeDrawReason::DispatchFailure })
    {
        Harness other(NativeDrawMode::Skip);
        other.ledger.BeginDraw(NativeDrawHook::AutomaticIndex, kCaller);
        other.ledger.FinishDraw(1, NativeDrawHook::AutomaticIndex, kCaller, reason);
        other.ledger.Kick(0x10);
        UNSCOPED_INFO(std::string("skip mode may not release a ") + rerevved::gpu::guest_d3d::NativeDrawReasonName(reason) + " skip");
        REQUIRE((!other.ledger.Pump() && other.sink.Writes().empty() &&
                 other.ledger.Snapshot().unowned.ends_with("_not_skippable")));
    }
}

void testFrontbufferException()
{
    for (auto mode : { NativeDrawMode::Strict, NativeDrawMode::Skip })
    {
        Harness h(mode);
        h.ledger.Resolve(kFrontbufferResolveCall, 0x1F000000);
        h.ledger.FinishResolve(1, true, false);
        h.ledger.Kick(0x10);
        UNSCOPED_INFO("frontbuffer ownership waits for VdSwap");
        REQUIRE(!h.ledger.Pump());
        h.ledger.Swap(0x1F000000);
        UNSCOPED_INFO("frontbuffer ownership waits for swap host output");
        REQUIRE(!h.ledger.Pump());
        h.draws.completed = 1;
        UNSCOPED_INFO("frontbuffer output owns the resolve in both modes without guest image bytes");
        REQUIRE((h.ledger.Pump() && h.sink.Writes() == std::vector<Write>{ { kWriteback, 0x10 } }));
    }
    Harness mismatch(NativeDrawMode::Skip);
    mismatch.ledger.Resolve(kFrontbufferResolveCall, 0x1F000000);
    mismatch.ledger.FinishResolve(1, true, false);
    mismatch.ledger.Kick(0x10);
    mismatch.ledger.Swap(0x1F400000);
    UNSCOPED_INFO("another scanout buffer cannot own a resolve");
    REQUIRE((!mismatch.ledger.Pump() && mismatch.ledger.Snapshot().unowned.starts_with("frontbuffer_resolve_mismatch")));
}

void testGuestImageOrder()
{
    constexpr std::uint32_t destination = 0x1E3B0000;
    Harness                 h;
    h.draws.image = rerevved::gpu::guest_d3d::GuestResolveImage{ destination, { 255, 255, 255, 255 } };
    h.ledger.Clear(1);
    h.ledger.Resolve(kFrontbufferResolveCall, destination);
    h.ledger.FinishResolve(2, false, false);
    h.ledger.Fence(kBlock, 7, 0x80);
    h.ledger.Kick(0x20);
    UNSCOPED_INFO("image waits for its host fence");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty()));
    h.draws.completed = 1;
    UNSCOPED_INFO("completed image releases");
    REQUIRE(h.ledger.Pump());
    UNSCOPED_INFO("image precedes B+0 and RPTR is last");
    REQUIRE((h.draws.flushed == std::vector<std::uint64_t>{ 2 } && h.sink.Writes() == std::vector<Write>{
                                                                                          { destination, 4 }, { kBlock + 4, 0x80 }, { kBlock, 7 }, { kWriteback, 0x20 } }));
    UNSCOPED_INFO("the take names the Resolve record's op mark, not the clear's, and the written report follows the write");
    REQUIRE((h.draws.taken == std::vector<std::uint64_t>{ 2 } && h.draws.written == h.draws.taken));

    // Two spans take their images in op-mark order, each by its Resolve
    // record's mark even when a later clear is the span's last admitted work.
    constexpr std::uint32_t other = 0x1E400000;
    Harness                 two;
    two.draws.images = { { 2, { destination, { 1, 2 } } }, { 5, { other, { 3, 4, 5 } } } };
    two.ledger.Resolve(kFrontbufferResolveCall, destination);
    two.ledger.FinishResolve(2, false, false);
    two.ledger.Clear(3);
    two.ledger.Kick(0x10);
    two.ledger.Resolve(kFrontbufferResolveCall, other);
    two.ledger.FinishResolve(5, false, false);
    two.ledger.Kick(0x20);
    two.draws.completed = 2;
    UNSCOPED_INFO("both spans take their own marks in order");
    REQUIRE((two.ledger.Pump() && two.draws.taken == std::vector<std::uint64_t>{ 2, 5 } && two.failures.empty()));
    UNSCOPED_INFO("each image lands before its span's RPTR");
    REQUIRE(two.sink.Writes() == std::vector<Write>{ { destination, 2 }, { kWriteback, 0x10 }, { other, 3 }, { kWriteback, 0x20 } });
    for (bool epoch : { false, true })
    {
        Harness closed;
        closed.draws.image = rerevved::gpu::guest_d3d::GuestResolveImage{ destination, { 255 } };
        closed.ledger.Resolve(kFrontbufferResolveCall, destination);
        closed.ledger.FinishResolve(1, false, false);
        closed.ledger.Kick(8);
        if (epoch)
            closed.ledger.CloseEpochWrites();
        else
            closed.ledger.Close();
        closed.draws.completed = 1;
        UNSCOPED_INFO("no image after close or epoch close");
        REQUIRE((!closed.ledger.Pump() && closed.sink.Writes().empty()));
    }
    Harness missing;
    missing.ledger.Resolve(kFrontbufferResolveCall, destination);
    missing.ledger.FinishResolve(1, false, false);
    missing.ledger.Kick(8);
    missing.draws.completed = 1;
    UNSCOPED_INFO("missing image fails strict before guest progress and is never reported written");
    REQUIRE((!missing.ledger.Pump() && missing.ledger.Failure() == "resolve_readback_failed" && missing.sink.Writes().empty() &&
             missing.draws.written.empty()));
    Harness detailed;
    detailed.draws.imageError = "readback_lost";
    detailed.ledger.Resolve(kFrontbufferResolveCall, destination);
    detailed.ledger.FinishResolve(1, false, false);
    detailed.ledger.Kick(8);
    detailed.draws.completed = 1;
    UNSCOPED_INFO("the readback failure carries the source's reason");
    REQUIRE((!detailed.ledger.Pump() && detailed.ledger.Failure() == "resolve_readback_failed: readback_lost"));
    // Shutdown closes the source before the ledger; that is not a readback failure.
    Harness closing;
    closing.draws.closing = true;
    closing.ledger.Resolve(kFrontbufferResolveCall, destination);
    closing.ledger.FinishResolve(1, false, false);
    closing.ledger.Kick(8);
    closing.draws.completed = 1;
    UNSCOPED_INFO("a closing source holds the resolve span without failing");
    REQUIRE((!closing.ledger.Pump() && !closing.ledger.Pump() && closing.failures.empty() && closing.ledger.Snapshot().unowned.empty() &&
             closing.sink.Writes().empty()));
    closing.ledger.Close();
    UNSCOPED_INFO("ledger close after a closing source stays quiet");
    REQUIRE((!closing.ledger.Pump() && closing.failures.empty()));
    // The guest keeps running after the window close; its later refusals are the close.
    for (const auto mode : { NativeDrawMode::Strict, NativeDrawMode::Census })
    {
        Harness late(mode);
        late.ledger.BeginClose();
        late.ledger.BeginDraw(NativeDrawHook::IndexedBuffer, kCaller);
        late.ledger.FinishDraw(1, NativeDrawHook::IndexedBuffer, kCaller, NativeDrawReason::NoNativeRoute, "indexed_buffer_texture_extent");
        late.ledger.Clear(0, "tiled_scanout_in_progress");
        late.ledger.Resolve(kFrontbufferResolveCall, destination);
        late.ledger.FinishResolve(0, false, true);
        late.ledger.Kick(8);
        late.draws.completed = 1;
        UNSCOPED_INFO("refusals after BeginClose hold the span without a failure or census form");
        REQUIRE((!late.ledger.Pump() && late.failures.empty() && !late.ledger.Failure() && late.censused.empty() && late.ledger.Census().empty() && late.sink.Writes().empty()));
    }
    Harness partial(NativeDrawMode::Skip);
    partial.ledger.Resolve(kFrontbufferResolveCall, destination);
    partial.ledger.FinishResolve(1, false, true);
    partial.ledger.Kick(8);
    partial.draws.completed = 1;
    UNSCOPED_INFO("skip cannot release partial source bytes");
    REQUIRE((!partial.ledger.Pump() && partial.ledger.Snapshot().unowned == "resolve_source_partial" && partial.sink.Writes().empty()));
}

// Takes land older held images first; the sink stops all writes at close.
void testHeldGuestImages()
{
    using rerevved::gpu::guest_d3d::GuestResolveImage;
    constexpr std::uint32_t destination = 0x1E3B0000, other = 0x1E400000;
    Harness                 held;
    held.draws.holds = { 2 };
    held.ledger.Resolve(kFrontbufferResolveCall, destination);
    held.ledger.FinishResolve(2, false, false);
    held.ledger.Fence(kBlock, 7, 0x80);
    held.ledger.Kick(0x20);
    held.draws.completed = 1;
    UNSCOPED_INFO("a held image releases its span");
    REQUIRE((held.ledger.Pump() && held.failures.empty()));
    UNSCOPED_INFO("a held image writes nothing and is not reported written");
    REQUIRE((held.sink.Writes() == std::vector<Write>{ { kBlock + 4, 0x80 }, { kBlock, 7 }, { kWriteback, 0x20 } } && held.draws.written.empty() &&
             held.draws.taken == std::vector<std::uint64_t>{ 2 }));

    Harness ordered;
    ordered.draws.images = { { 5, { other, { 3, 4, 5 } } } };
    ordered.draws.before = { { 5, { { 2, GuestResolveImage{ destination, { 1, 2 } } }, { 3, GuestResolveImage{ destination + 0x100, { 9 } } } } } };
    ordered.ledger.Resolve(kFrontbufferResolveCall, other);
    ordered.ledger.FinishResolve(5, false, false);
    ordered.ledger.Kick(0x20);
    ordered.draws.completed = 1;
    UNSCOPED_INFO("a take with older held images releases");
    REQUIRE((ordered.ledger.Pump() && ordered.failures.empty()));
    UNSCOPED_INFO("older held images land first, in op-mark order, each reported written");
    REQUIRE((ordered.sink.Writes() == std::vector<Write>{ { destination, 2 }, { destination + 0x100, 1 }, { other, 3 }, { kWriteback, 0x20 } } &&
             ordered.draws.written == std::vector<std::uint64_t>{ 2, 3, 5 }));

    Harness lost;
    lost.draws.images     = { { 5, { other, { 3 } } } };
    lost.draws.before     = { { 5, { { 2, GuestResolveImage{ destination, { 1 } } } } } };
    lost.sink.failImageAt = destination;
    lost.ledger.Resolve(kFrontbufferResolveCall, other);
    lost.ledger.FinishResolve(5, false, false);
    lost.ledger.Kick(0x20);
    lost.draws.completed = 1;
    UNSCOPED_INFO("an older held image that cannot land fails the record before its own image");
    REQUIRE((!lost.ledger.Pump() && lost.ledger.Failure() == "resolve_readback_failed: held_image_unwritten: op mark 2" && lost.sink.Writes().empty() &&
             lost.draws.written.empty()));

    Harness gate;
    bool    ran = false;
    UNSCOPED_INFO("the gate writes an image through the sink and refuses an empty one");
    REQUIRE((gate.ledger.WithImageWrites([&](const GuestImageWriter& write)
                                         {
                                             ran = write(GuestResolveImage{ destination, { 7, 7, 7 } }) && !write(GuestResolveImage{ destination, {} });
                                         }) &&
             ran && gate.sink.Writes() == std::vector<Write>{ { destination, 3 } }));
    gate.ledger.Close();
    ran = false;
    UNSCOPED_INFO("a closed ledger runs no held write");
    REQUIRE((!gate.ledger.WithImageWrites([&](const GuestImageWriter&)
                                          {
                                              ran = true;
                                          }) &&
             !ran));
}

// Takes each mark as a held image, one span each, and pumps them all.
void holdImages(Harness& h, const std::vector<std::uint64_t>& marks)
{
    constexpr std::uint32_t destination = 0x1E3B0000;
    h.draws.holds.insert(h.draws.holds.end(), marks.begin(), marks.end());
    std::uint32_t pointer = 0;
    for (const auto mark : marks)
    {
        h.ledger.Resolve(kFrontbufferResolveCall, destination);
        h.ledger.FinishResolve(mark, false, false);
        h.ledger.Kick(pointer += 0x10);
    }
    h.draws.completed = marks.size();
    UNSCOPED_INFO("the held images release their spans");
    REQUIRE((h.ledger.Pump() && h.failures.empty()));
}

// The final image tally counts the images held and not settled at close.
void testImageDebt()
{
    using rerevved::gpu::guest_d3d::GuestResolveImage;
    constexpr std::uint32_t destination = 0x1E3B0000;
    const auto              finalImages = [](Harness& h)
    {
        h.ledger.Close();
        return h.ledger.Snapshot().finalAbandoned.images;
    };
    {
        Harness unsettled;
        holdImages(unsettled, { 2, 3 });
        UNSCOPED_INFO("held images nobody settled are all unsettled at close");
        REQUIRE(finalImages(unsettled) == 2);
    }
    {
        // Written: the holder reports each write; a gate write alone settles nothing.
        Harness written;
        holdImages(written, { 2, 3 });
        REQUIRE(written.ledger.WithImageWrites([&](const GuestImageWriter& write)
                                               {
                                                   write(GuestResolveImage{ destination, { 1 } });
                                               }));
        UNSCOPED_INFO("a write the holder has not reported leaves its image unsettled");
        REQUIRE(written.draws.debt->Held() == 2);
        written.draws.debt->Retire(2);
        UNSCOPED_INFO("the reported write settles that image only");
        REQUIRE(written.draws.debt->Held() == 1);
        UNSCOPED_INFO("a repeated or unknown report settles nothing more");
        written.draws.debt->Retire(2);
        written.draws.debt->Retire(77);
        REQUIRE(finalImages(written) == 1);
    }
    {
        // Dropped after its record applied.
        Harness dropped;
        holdImages(dropped, { 2, 3 });
        dropped.draws.debt->Retire(3);
        dropped.draws.debt->Retire(2);
        UNSCOPED_INFO("held then dropped images are not owed at close");
        REQUIRE((finalImages(dropped) == 0 && dropped.ledger.Snapshot().finalAbandoned.empty()));
    }
    {
        // Bookkeeping that failed at Begin leaves the image counted, not omitted.
        GuestImageDebt debt;
        debt.End(9, true);
        UNSCOPED_INFO("an untracked held image is counted and cannot be retired");
        debt.Retire(9);
        REQUIRE((debt.Held() == 1 && debt.Tracked() == 0));
        debt.Begin(4);
        debt.End(4, true);
        debt.Retire(4);
        UNSCOPED_INFO("a tracked image retires its entry in the held phase");
        REQUIRE((debt.Held() == 1 && debt.Tracked() == 0));
        debt.Begin(5);
        debt.Retire(5);
        debt.End(5, true);
        UNSCOPED_INFO("a retire during the take erases its entry at End");
        REQUIRE((debt.Held() == 1 && debt.Tracked() == 0));
        debt.Begin(6);
        debt.End(6, false);
        UNSCOPED_INFO("a take that held nothing erases its entry");
        REQUIRE((debt.Held() == 1 && debt.Tracked() == 0));
    }
    {
        // Dropped before the take reached it: the take still answers held.
        Harness early;
        early.draws.droppedAtTake = { 2 };
        holdImages(early, { 2, 3 });
        UNSCOPED_INFO("an image dropped before its take is never counted");
        REQUIRE(finalImages(early) == 1);
    }
    {
        // Older held images land before a take's own image, each settling once.
        Harness ordered;
        holdImages(ordered, { 2, 3 });
        ordered.draws.before = { { 5, { { 2, GuestResolveImage{ destination, { 1, 2 } } }, { 3, GuestResolveImage{ destination + 0x100, { 9 } } } } } };
        ordered.draws.holds.push_back(5);
        ordered.ledger.Resolve(kFrontbufferResolveCall, destination);
        ordered.ledger.FinishResolve(5, false, false);
        ordered.ledger.Kick(0x30);
        ordered.draws.completed = 3;
        REQUIRE((ordered.ledger.Pump() && ordered.failures.empty()));
        UNSCOPED_INFO("the older images are written in op-mark order and reported");
        REQUIRE(ordered.draws.written == std::vector<std::uint64_t>{ 2, 3 });
        UNSCOPED_INFO("only the newer held image remains unsettled");
        REQUIRE(ordered.draws.debt->Held() == 1);
        ordered.draws.debt->Retire(2);
        UNSCOPED_INFO("a holder report of an already written image does not retire another");
        REQUIRE(finalImages(ordered) == 1);
    }
    {
        // A failed older write settles that image as failed and fails the record.
        Harness lost;
        holdImages(lost, { 2 });
        lost.draws.images     = { { 5, { destination, { 3 } } } };
        lost.draws.before     = { { 5, { { 2, GuestResolveImage{ destination + 0x100, { 1 } } } } } };
        lost.sink.failImageAt = destination + 0x100;
        lost.ledger.Resolve(kFrontbufferResolveCall, destination);
        lost.ledger.FinishResolve(5, false, false);
        lost.ledger.Kick(0x30);
        lost.draws.completed = 2;
        UNSCOPED_INFO("the failed older write fails the record");
        REQUIRE((!lost.ledger.Pump() && lost.ledger.Failure() == "resolve_readback_failed: held_image_unwritten: op mark 2"));
        UNSCOPED_INFO("the failed image is settled and the take's own image was never held");
        REQUIRE(finalImages(lost) == 0);
        UNSCOPED_INFO("the failed older write is counted where the close proof reads");
        REQUIRE(lost.draws.debt->Failures() == 1);
    }
    {
        // Census mode skips the later resolve after the older write fails; the failure must still count.
        Harness census(NativeDrawMode::Census);
        holdImages(census, { 2 });
        census.draws.images     = { { 5, { destination, { 3 } } } };
        census.draws.before     = { { 5, { { 2, GuestResolveImage{ destination + 0x100, { 1 } } } } } };
        census.sink.failImageAt = destination + 0x100;
        census.ledger.Resolve(kFrontbufferResolveCall, destination);
        census.ledger.FinishResolve(5, false, false);
        census.ledger.Kick(0x30);
        census.draws.completed = 2;
        census.ledger.Pump();
        UNSCOPED_INFO("a failed older write in census mode retires the debt and counts one failure");
        REQUIRE((finalImages(census) == 0 && census.draws.debt->Failures() == 1));
    }
    {
        // A sink that throws on an older image's write settles that image as failed.
        Harness thrown;
        holdImages(thrown, { 2, 3 });
        thrown.draws.before      = { { 5, { { 2, GuestResolveImage{ destination + 0x100, { 1 } } }, { 3, GuestResolveImage{ destination + 0x200, { 1 } } } } } };
        thrown.draws.images      = { { 5, { destination, { 3 } } } };
        thrown.sink.throwImageAt = destination + 0x100;
        thrown.ledger.Resolve(kFrontbufferResolveCall, destination);
        thrown.ledger.FinishResolve(5, false, false);
        thrown.ledger.Kick(0x30);
        thrown.draws.completed = 3;
        UNSCOPED_INFO("the throw fails the record");
        REQUIRE((!thrown.ledger.Pump() && thrown.ledger.Failure() == "resolve_readback_failed: guest_image_threw"));
        UNSCOPED_INFO("the image whose write threw is settled; the one never attempted stays owed");
        REQUIRE(finalImages(thrown) == 1);
        UNSCOPED_INFO("the thrown write is counted as a failure");
        REQUIRE(thrown.draws.debt->Failures() == 1);
    }
    {
        // A closing source writes nothing and leaves the older image held.
        Harness closing;
        holdImages(closing, { 2 });
        closing.draws.closing = true;
        closing.draws.before  = { { 5, { { 2, GuestResolveImage{ destination, { 1 } } } } } };
        closing.ledger.Resolve(kFrontbufferResolveCall, destination);
        closing.ledger.FinishResolve(5, false, false);
        closing.ledger.Kick(0x30);
        closing.draws.completed = 2;
        closing.ledger.Pump();
        UNSCOPED_INFO("a closing take leaves the older image owed");
        REQUIRE((closing.draws.written.empty() && finalImages(closing) == 1));
    }
    {
        // Close waits for a gate write in flight, which fails; its image settles failed.
        Harness            racing;
        std::promise<void> inside, release, closed;
        std::atomic<bool>  closerRunning = false;
        holdImages(racing, { 2, 3 });
        racing.sink.failImageAt = destination;
        bool        wrote = true, ran = false;
        std::thread writer([&]
                           {
                               ran = racing.ledger.WithImageWrites([&](const GuestImageWriter& write)
                                                                   {
                                                                       inside.set_value();
                                                                       release.get_future().wait();
                                                                       wrote = write(GuestResolveImage{ destination, { 1 } });
                                                                       racing.draws.debt->Retire(2);
                                                                   });
                           });
        inside.get_future().wait();
        std::thread closer([&]
                           {
                               closerRunning = true;
                               racing.ledger.Close();
                               closed.set_value();
                           });
        // The closer is running and the writer is blocked inside the gate; a Close that
        // does not wait for the gate finishes here, before the write settles.
        while (!closerRunning)
            std::this_thread::yield();
        UNSCOPED_INFO("the close waits while the write is in flight");
        REQUIRE(closed.get_future().wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);
        release.set_value();
        writer.join();
        closer.join();
        UNSCOPED_INFO("the write failed, was settled, and the close saw the settled tally");
        REQUIRE((ran && !wrote && racing.ledger.Snapshot().finalAbandoned.images == 1));
        racing.draws.debt->Retire(3);
        UNSCOPED_INFO("a settle after the close leaves the closed figure");
        REQUIRE(racing.ledger.Snapshot().finalAbandoned.images == 1);
    }
    {
        // Many frames, each image settled once by a write, a drop or a later image.
        constexpr std::uint64_t    frames = 300;
        Harness                    steady;
        std::vector<std::uint64_t> marks, settle;
        for (std::uint64_t i = 0; i < frames; ++i)
        {
            const auto mark = 2 + 2 * i;
            marks.push_back(mark);
            if (i % 3 == 2)
                steady.draws.before[mark] = { { mark - 2, GuestResolveImage{ destination, { 1 } } } };
            if (i % 3 != 1)
                settle.push_back(mark);
        }
        holdImages(steady, marks);
        UNSCOPED_INFO("the images the later takes wrote are settled, the rest are owed");
        REQUIRE(steady.draws.debt->Held() == settle.size());
        for (const auto mark : settle)
            steady.draws.debt->Retire(mark);
        UNSCOPED_INFO("every image settled leaves a zero tally, no tracked mark and an empty close");
        REQUIRE((finalImages(steady) == 0 && steady.draws.debt->Tracked() == 0 && steady.ledger.Snapshot().finalAbandoned.empty()));
    }
}

// An image with runs writes each run at physical + offset and nothing else.
void testGuestImageRuns()
{
    constexpr std::uint32_t   destination = 0x1E3B0000;
    std::vector<std::uint8_t> bytes(0x3000);
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(i ^ ((i >> 8) * 17));
    using rerevved::gpu::guest_d3d::GuestResolveImage;
    using rerevved::gpu::guest_d3d::GuestResolveRun;
    const auto submit = [&](Harness& h, const GuestResolveImage& image)
    {
        h.draws.image = image;
        h.ledger.Clear(1);
        h.ledger.Resolve(kFrontbufferResolveCall, image.physical);
        h.ledger.FinishResolve(2, false, false);
        h.ledger.Fence(kBlock, 7, 0x80);
        h.ledger.Kick(0x20);
        h.draws.completed = 1;
    };
    const std::vector<GuestResolveRun> runs{ { 0, 0x10 }, { 0x1000, 0x20 }, { 0x2FF0, 0x10 } };

    Harness h;
    submit(h, { destination, bytes, runs });
    UNSCOPED_INFO("an image with runs releases");
    REQUIRE((h.ledger.Pump() && h.failures.empty()));
    UNSCOPED_INFO("each run lands at physical + offset before B+0 and RPTR");
    REQUIRE(h.sink.Writes() == std::vector<Write>{ { destination, 0x10 }, { destination + 0x1000, 0x20 }, { destination + 0x2FF0, 0x10 }, { kBlock + 4, 0x80 }, { kBlock, 7 }, { kWriteback, 0x20 } });
    UNSCOPED_INFO("each run carries its own bytes");
    REQUIRE((h.sink.imageBytes.size() == 3 && std::equal(h.sink.imageBytes[1].begin(), h.sink.imageBytes[1].end(), bytes.begin() + 0x1000) &&
             std::equal(h.sink.imageBytes[2].begin(), h.sink.imageBytes[2].end(), bytes.begin() + 0x2FF0)));

    // A failing second run fails the record; the first run stays written and
    // nothing after it, including RPTR, is.
    Harness failing;
    failing.sink.failImageAt = destination + 0x1000;
    submit(failing, { destination, bytes, runs });
    UNSCOPED_INFO("a failing run fails the record after the earlier runs");
    REQUIRE((!failing.ledger.Pump() && failing.ledger.Failure() == "resolve_readback_failed" &&
             failing.sink.Writes() == std::vector<Write>{ { destination, 0x10 } }));

    // A run outside the image fails before any write.
    for (const auto& bad : { GuestResolveRun{ 0x2FF8, 0x10 }, GuestResolveRun{ 0x3000, 4 }, GuestResolveRun{ 0x3004, 4 }, GuestResolveRun{ 8, 0 } })
    {
        Harness malformed;
        submit(malformed, { destination, bytes, { { 0, 0x10 }, bad } });
        UNSCOPED_INFO("a malformed run list writes nothing");
        REQUIRE((!malformed.ledger.Pump() && malformed.ledger.Failure() == "resolve_readback_failed" && malformed.sink.Writes().empty()));
    }
    // A run whose physical address wraps past 4 GiB is malformed too.
    Harness wrapping;
    submit(wrapping, { 0xFFFFFF00, bytes, { { 0, 0x10 }, { 0x100, 0x10 } } });
    UNSCOPED_INFO("a run that wraps the physical address writes nothing");
    REQUIRE((!wrapping.ledger.Pump() && wrapping.ledger.Failure() == "resolve_readback_failed" && wrapping.sink.Writes().empty()));
}

// Close/CloseEpochWrites wait for copy; gated copy-side close waits.
void testCloseDuringImage()
{
    for (bool epoch : { false, true })
    {
        Harness h;
        h.draws.image     = rerevved::gpu::guest_d3d::GuestResolveImage{ 0x1E3B0000, { 255 } };
        h.draws.completed = 1;
        h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
        h.ledger.FinishResolve(1, false, false);
        h.ledger.Fence(kBlock, 7, 8);
        h.ledger.Kick(8);
        std::latch               entered(1), closing(1);
        std::mutex               gate;
        std::condition_variable  changed;
        bool                     closed = false, closedInsideCopy = false;
        std::atomic<std::size_t> writesAtClose{ 0 };
        h.sink.copying = [&]
        {
            entered.count_down();
            closing.wait();
            std::unique_lock lock(gate);
            closedInsideCopy = changed.wait_for(lock, std::chrono::milliseconds(500), [&]
                                                {
                                                    return closed;
                                                });
        };
        std::thread pump([&]
                         {
                             h.ledger.Pump();
                         });
        entered.wait();
        std::thread closer([&]
                           {
                               closing.count_down();
                               if (epoch)
                                   h.ledger.CloseEpochWrites();
                               else
                                   h.ledger.Close();
                               writesAtClose = h.sink.Writes().size();
                               {
                                   std::lock_guard lock(gate);
                                   closed = true;
                               }
                               changed.notify_all();
                           });
        closer.join();
        pump.join();
        UNSCOPED_INFO("teardown cannot return while a bulk copy is in flight");
        REQUIRE(!closedInsideCopy);
        const auto writes = h.sink.Writes();
        UNSCOPED_INFO("the in-flight image finishes before teardown returns and nothing is written after it");
        REQUIRE((!writes.empty() && writes.front().first == 0x1E3B0000 && writesAtClose == writes.size()));
        h.ledger.Pump();
        UNSCOPED_INFO("nothing writes after completed teardown");
        REQUIRE(writes == h.sink.Writes());
    }
}

// A missed copy hook fails at the next record instead of holding forever.
void testResolveCopyGuard()
{
    Harness strict;
    strict.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    UNSCOPED_INFO("the debt view names the awaited copy hook");
    REQUIRE(strict.ledger.Snapshot().oldestRecord == "resolve at 0x8250afec awaiting its copy words");
    strict.ledger.Kick(0x10);
    UNSCOPED_INFO("strict fails at the kick that follows a resolve without its copy words");
    REQUIRE((strict.failures.size() == 1 && strict.failures[0].detail == "resolve_copy_not_captured" &&
             strict.failures[0].kind == ProgressKind::Resolve && strict.failures[0].address == kFrontbufferResolveCall));
    strict.ledger.FinishResolve(1, false, false);
    UNSCOPED_INFO("a late copy cannot revive the abandoned resolve");
    REQUIRE((strict.failures.size() == 1 && !strict.ledger.Pump()));

    Harness skip(NativeDrawMode::Skip);
    skip.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    skip.ledger.Resolve(kFrontbufferResolveCall, 0x1F000000);
    skip.ledger.FinishResolve(1, true, false);
    skip.ledger.Kick(0x10);
    skip.ledger.Swap(0x1F000000);
    skip.draws.completed = 1;
    const auto snapshot  = skip.ledger.Snapshot();
    UNSCOPED_INFO("skip names the abandoned resolve as the span's blocker: " + snapshot.unowned);
    REQUIRE((!skip.ledger.Pump() && skip.sink.Writes().empty() && snapshot.unowned == "resolve_copy_not_captured" &&
             snapshot.oldestRecord == "resolve at 0x8250afec" && skip.failures.empty()));
}

// Clears write only EDRAM; skip mode releases an unsupported one as partial.
void testUnsupportedClear()
{
    Harness skip(NativeDrawMode::Skip);
    skip.ledger.Clear(0, "clear_state_unreadable");
    skip.ledger.Fence(kBlock, 3, 0x40);
    skip.ledger.Kick(0x10);
    UNSCOPED_INFO("skip mode releases a span with an unsupported clear");
    REQUIRE((skip.ledger.Pump() && skip.failures.empty()));
    UNSCOPED_INFO("the span and its swap epoch are partial");
    REQUIRE((skip.ledger.Snapshot().partialSpans == 1 && skip.ledger.Swap(0x1F000000)));

    Harness strict;
    strict.ledger.Clear(0, "clear_state_unreadable");
    strict.ledger.Kick(0x10);
    UNSCOPED_INFO("strict fails at an unsupported clear");
    REQUIRE((!strict.ledger.Pump() && strict.failures.size() == 1 && strict.failures[0].detail == "clear_state_unreadable" &&
             strict.failures[0].kind == ProgressKind::Clear));
}

// Strict mode stops; census reports each refusal once and releases fences.
void testCensusMode()
{
    constexpr std::uint32_t destination = 0x1E3B0000;
    const std::string       unmodeled   = "resolve_source_unmodeled: other_source (fixture)";
    const std::string       encode      = "guest_resolve_encode_failed: fixture";

    Harness strict;
    strict.ledger.Resolve(kFrontbufferResolveCall, destination);
    strict.ledger.FinishResolve(0, false, false, unmodeled);
    strict.ledger.Fence(kBlock, 3, 0x40);
    strict.ledger.Kick(0x10);
    UNSCOPED_INFO("strict mode fails at an unmodeled resolve source and releases nothing");
    REQUIRE((!strict.ledger.Pump() && strict.sink.Writes().empty() && strict.failures.size() == 1 && strict.failures[0].detail == unmodeled &&
             strict.ledger.Failure() == unmodeled && strict.censused.empty() && strict.ledger.Census().empty()));

    Harness readback;
    readback.draws.imageError = encode;
    readback.ledger.Resolve(kFrontbufferResolveCall, destination);
    readback.ledger.FinishResolve(1, false, false);
    readback.ledger.Fence(kBlock, 3, 0x40);
    readback.ledger.Kick(0x10);
    readback.draws.completed = 100;
    for (int i = 0; i < 3; ++i)
        readback.ledger.Pump();
    UNSCOPED_INFO("strict mode fails at a failed resolve readback before the span's fence");
    REQUIRE((readback.sink.Writes().empty() && readback.failures.size() == 1 && readback.failures[0].detail == "resolve_readback_failed: " + encode));

    Harness h(NativeDrawMode::Census);
    h.draws.completed  = 100;
    const auto pumpAll = [&]
    {
        for (int i = 0; i < 4; ++i)
            h.ledger.Pump();
    };
    // An unmodeled resolve source, then an unsupported clear.
    h.ledger.Resolve(kFrontbufferResolveCall, destination);
    h.ledger.FinishResolve(0, false, false, unmodeled);
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    pumpAll();
    h.ledger.Clear(0, "clear_form_unsupported: color rect");
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Kick(0x20);
    pumpAll();
    // A failed readback of an admitted resolve.
    h.draws.imageError = encode;
    h.ledger.Resolve(kFrontbufferResolveCall, destination);
    h.ledger.FinishResolve(1, false, false);
    h.ledger.Fence(kBlock, 7, 0xC0);
    h.ledger.Kick(0x30);
    pumpAll();
    // The same resolve form again, a refused draw and a swap-time failure.
    h.ledger.Resolve(kFrontbufferResolveCall, destination);
    h.ledger.FinishResolve(0, false, false, unmodeled);
    h.ledger.BeginDraw(NativeDrawHook::NonindexedUp, kCaller);
    h.ledger.FinishDraw(2, NativeDrawHook::NonindexedUp, kCaller, NativeDrawReason::NoNativeRoute);
    h.ledger.Fence(kBlock, 9, 0x100);
    h.ledger.Kick(0x40);
    h.ledger.Fail("native frame at VdSwap: fixture", ProgressKind::Swap, 0x1F000000);
    h.ledger.Fence(kBlock, 11, 0x140);
    h.ledger.Kick(0x50);
    pumpAll();

    UNSCOPED_INFO("census mode never fails the session for these forms");
    REQUIRE((h.failures.empty() && !h.ledger.Failure()));
    UNSCOPED_INFO("every span releases its fence and RPTR past the skipped operations");
    REQUIRE((readPointers(h.sink) == std::vector<std::uint32_t>{ 0x10, 0x20, 0x30, 0x40, 0x50 } && h.sink.words[kBlock] == 11 &&
             h.sink.words[kBlock + kCursorOffset] == 0x140 && h.ledger.Snapshot().spansReleased == 5));
    UNSCOPED_INFO("a skipped resolve writes no guest image");
    REQUIRE(h.sink.imageBytes.empty());
    std::vector<std::string> reported;
    for (const auto& form : h.censused)
        reported.push_back(form.detail);
    const std::vector<std::string> expected{ unmodeled,
                                             "clear_form_unsupported: color rect",
                                             "resolve_readback_failed: " + encode,
                                             "draw nonindexed_up from 0x82303e40: no_native_route",
                                             "native frame at VdSwap: fixture" };
    UNSCOPED_INFO("each distinct form is reported once, in first-seen order");
    REQUIRE(reported == expected);
    const auto forms = h.ledger.Census();
    UNSCOPED_INFO("the census counts each form with its kind and address");
    REQUIRE((forms.size() == expected.size() && forms[0].count == 2 && forms[0].failure.kind == ProgressKind::Resolve &&
             forms[0].failure.address == kFrontbufferResolveCall && forms[1].count == 1 && forms[1].failure.kind == ProgressKind::Clear &&
             forms[4].failure.kind == ProgressKind::Swap));

    // Per-operation counters do not make a new form.
    Harness marks(NativeDrawMode::Census);
    marks.draws.completed = 100;
    for (std::uint32_t mark = 1; mark <= 2; ++mark)
    {
        marks.draws.imageError = std::format("guest_image_missing: op mark {}", mark);
        marks.ledger.Resolve(kFrontbufferResolveCall, destination);
        marks.ledger.FinishResolve(mark, false, false);
        marks.ledger.Kick(0x10 * mark);
        for (int i = 0; i < 4; ++i)
            marks.ledger.Pump();
    }
    const auto markForms = marks.ledger.Census();
    UNSCOPED_INFO("readbacks that differ only by op mark share one form");
    REQUIRE((marks.censused.size() == 1 && marks.censused[0].detail == "resolve_readback_failed: guest_image_missing: op mark 1" &&
             markForms.size() == 1 && markForms[0].count == 2 && readPointers(marks.sink) == std::vector<std::uint32_t>{ 0x10, 0x20 }));
    UNSCOPED_INFO("each skipped admitted resolve retires its pending image");
    REQUIRE((marks.draws.skipped == std::vector<std::uint64_t>{ 1, 2 } && marks.draws.written.empty()));

    // A failed flush still waits for the work submitted before it.
    Harness flushed(NativeDrawMode::Census);
    flushed.draws.refuse    = true;
    flushed.draws.submitted = 5;
    flushed.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    flushed.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    flushed.ledger.Fence(kBlock, 3, 0x40);
    flushed.ledger.Kick(0x10);
    flushed.draws.completed = 4;
    for (int i = 0; i < 4; ++i)
        flushed.ledger.Pump();
    UNSCOPED_INFO("the span waits for the submitted fence after a failed flush");
    REQUIRE((flushed.sink.Writes().empty() && flushed.censused.size() == 1 && flushed.censused[0].detail == "draw_flush_failed: fixture_flush_refused"));
    flushed.draws.completed = 5;
    UNSCOPED_INFO("the span releases once the earlier submission completes");
    REQUIRE((flushed.ledger.Pump() && readPointers(flushed.sink) == std::vector<std::uint32_t>{ 0x10 } && flushed.failures.empty()));

    // A fatal failure, such as a stopped draw stream or device loss, fails
    // the session in census mode too: only the span closed before it releases.
    Harness fatal(NativeDrawMode::Census);
    fatal.ledger.Fail("native_frame_failed: fixture_refused", ProgressKind::Draw, 0);
    fatal.ledger.Fence(kBlock, 3, 0x40);
    fatal.ledger.Kick(0x10);
    fatal.ledger.Fence(kBlock, 5, 0x80);
    fatal.ledger.Fail("native_device_lost", ProgressKind::Draw, 0, true);
    fatal.ledger.Kick(0x20);
    UNSCOPED_INFO("census counts a recoverable failure and fails the session at a fatal one");
    REQUIRE((fatal.censused.size() == 1 && fatal.censused[0].detail == "native_frame_failed: fixture_refused" && fatal.failures.size() == 1 &&
             fatal.failures[0].detail == "native_device_lost" && fatal.ledger.Failure() == "native_device_lost"));
    for (int i = 0; i < 3; ++i)
        fatal.ledger.Pump();
    UNSCOPED_INFO("the span closed before the fatal failure releases, and no later one");
    REQUIRE(readPointers(fatal.sink) == std::vector<std::uint32_t>{ 0x10 });
}

void testGpuWait()
{
    Harness h;
    h.sink.handler = clearCpuBit; // the flip callback does not clear S2+4 here
    h.ledger.ScratchWrite(kFlip, 1, 0x826A419C);
    h.ledger.GpuWait(kFlip, 1, 0x826A419C);
    h.ledger.Callback(kScratch, kCallback, 0x100, 0, std::nullopt);
    h.ledger.GpuWait(kFlip, 0, 0x826A42BC);
    h.ledger.Fence(kBlock, 9, 0x44);
    h.ledger.Kick(0x30);
    UNSCOPED_INFO("the span holds at the flip wait");
    REQUIRE(!h.ledger.Pump());
    auto writes = h.sink.Writes();
    UNSCOPED_INFO("the scratch write satisfies the first wait and the callback runs");
    REQUIRE((!writes.empty() && writes.front() == Write{ kFlip, 1 } && h.sink.interrupts.size() == 1));
    UNSCOPED_INFO("records after the unmet wait are not applied");
    REQUIRE(std::none_of(writes.begin(), writes.end(), [](const Write& write)
                         {
                             return write.first == kBlock || write.first == kWriteback;
                         }));
    UNSCOPED_INFO("the debt view names the wait");
    REQUIRE(h.ledger.Snapshot().oldestRecord == "gpu_wait at 0x826a42bc");
    const auto held = writes.size();
    UNSCOPED_INFO("polling does not repeat effects");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().size() == held));
    h.sink.Set(kFlip, 0); // the flip callback or vblank clears the pending flip
    UNSCOPED_INFO("the guest word change releases the span");
    REQUIRE(h.ledger.Pump());
    writes = h.sink.Writes();
    UNSCOPED_INFO("the fence and RPTR follow the satisfied wait");
    REQUIRE((writes.size() == held + 3 && writes[held] == Write{ kBlock + kCursorOffset, 0x44 } && writes.back() == Write{ kWriteback, 0x30 }));
    UNSCOPED_INFO("the callback is not raised again");
    REQUIRE(h.sink.interrupts.size() == 1);
}

void testSourceOneSequencing()
{
    Harness h; // the handler leaves S2+0 set until the test clears it
    h.ledger.Callback(kScratch, kCallback, 0x77, 0, std::nullopt);
    h.ledger.Kick(0x8);
    UNSCOPED_INFO("the span waits for S2+0 to clear");
    REQUIRE(!h.ledger.Pump());
    UNSCOPED_INFO("callback, parameter, then mask are written before the interrupt; 0x0BADF00D waits");
    REQUIRE(h.sink.Writes() == std::vector<Write>{ { kScratch + kScratchCallbackOffset, kCallback }, { kScratch + kScratchParameterOffset, 0x77 }, { kScratch + kScratchMaskOffset, 4 } });
    UNSCOPED_INFO("mask 4 raises source 1 on CPU 2");
    REQUIRE(h.sink.interrupts == std::vector<std::uint32_t>{ kCallbackCpu });
    h.sink.Set(kScratch + kScratchMaskOffset, 0);
    UNSCOPED_INFO("a cleared mask completes the callback");
    REQUIRE(h.ledger.Pump());
    const auto writes = h.sink.Writes();
    UNSCOPED_INFO("the slot is retired with 0x0BADF00D before RPTR");
    REQUIRE((writes.size() == 5 && writes[3] == Write{ kScratch + kScratchCallbackOffset, kRetiredCallback } && writes[4] == Write{ kWriteback, 0x8 }));
    UNSCOPED_INFO("one interrupt per callback");
    REQUIRE(h.sink.interrupts.size() == 1);

    Harness flagFour;
    flagFour.ledger.Callback(kScratch, kCallback, 0x77, 4, std::nullopt);
    flagFour.ledger.Kick(0x8);
    UNSCOPED_INFO("flag 4 alone only waits for S2+0 and retires the slot");
    REQUIRE((flagFour.ledger.Pump() && flagFour.sink.interrupts.empty() &&
             flagFour.sink.Writes() == std::vector<Write>{ { kScratch + kScratchCallbackOffset, kRetiredCallback }, { kWriteback, 0x8 } }));

    Harness masked(NativeDrawMode::Skip);
    masked.ledger.Callback(kScratch, kCallback, 0x77, 0x01000006, std::nullopt);
    masked.ledger.Kick(0x8);
    UNSCOPED_INFO("a callback for another CPU has no model");
    REQUIRE((!masked.ledger.Pump() && masked.sink.Writes().empty() && masked.ledger.Snapshot().unowned == "callback_mask_0x1"));
}

// EndTiling accepts only Xenos's single-pass bin mask 0x80000000.
void testPredicatedCallback()
{
    for (const std::uint32_t mask : { 0x0U, 0x3U, 0xCU, 0xFU, 0xFFFFFFFFU })
    {
        Harness predicated(NativeDrawMode::Skip);
        predicated.ledger.Callback(kScratch, kCallback, 0x77, 0, mask);
        predicated.ledger.Kick(0x8);
        const auto expected = std::format("callback_predicated {:#x}", mask);
        UNSCOPED_INFO("a predicated callback with mask other than 0x80000000 has no model: " + expected);
        REQUIRE((!predicated.ledger.Pump() && predicated.sink.Writes().empty() && predicated.ledger.Snapshot().unowned == expected));
    }

    // The first-pass callback waits for the 0x826AC32C callback's buffer to be
    // submitted, here with flags 4 alone so only the first one interrupts.
    Harness once(NativeDrawMode::Strict);
    once.ledger.Callback(kScratch, kCallback, 0x77, 0x04000006, 0x80000000);
    once.ledger.Kick(0x8);
    UNSCOPED_INFO("a kick of another buffer does not release the first-pass callback");
    REQUIRE((once.ledger.Pump() && once.sink.Writes() == std::vector<Write>{ { kWriteback, 0x8 } } && once.sink.interrupts.empty()));
    once.ledger.Callback(kScratch, kCallback, 0x78, 4, std::nullopt, kSideBuffer);
    once.ledger.DirectSubmit(kSideBuffer, 0x20);
    once.ledger.Kick(0x10);
    UNSCOPED_INFO("the first-pass callback waits for S2+0 to clear");
    REQUIRE(!once.ledger.Pump());
    UNSCOPED_INFO("the first-pass callback writes its slot and raises source 1 exactly once; 0x0BADF00D waits");
    REQUIRE((once.sink.Writes() == std::vector<Write>{ { kWriteback, 0x8 }, { kScratch + kScratchCallbackOffset, kCallback }, { kScratch + kScratchParameterOffset, 0x77 }, { kScratch + kScratchMaskOffset, 4 } } &&
             once.sink.interrupts == std::vector<std::uint32_t>{ kCallbackCpu } && once.ledger.Snapshot().callbacksReleased == 1 && once.failures.empty()));
    once.sink.Set(kScratch + kScratchMaskOffset, 0);
    UNSCOPED_INFO("a cleared mask retires the slot and releases RPTR without a second interrupt");
    REQUIRE((once.ledger.Pump() && once.sink.interrupts.size() == 1 && once.ledger.Snapshot().callbacksReleased == 1 &&
             once.sink.Writes().size() == 7 && once.sink.Writes()[4] == Write{ kScratch + kScratchCallbackOffset, kRetiredCallback } &&
             once.sink.Writes()[6] == Write{ kWriteback, 0x10 }));

    // The 0x826AC32C form follows with the same function and parameter, unpredicated.
    Harness pair(NativeDrawMode::Strict);
    pair.sink.handler = clearCpuBit;
    pair.ledger.Callback(kScratch, kCallback, 0x88, 0x04000006, 0x80000000);
    pair.ledger.Callback(kScratch, kCallback, 0x99, 0x04000007, std::nullopt, kSideBuffer);
    pair.ledger.DirectSubmit(kSideBuffer, 0x20);
    pair.ledger.Kick(0x10);
    UNSCOPED_INFO("a first-pass callback and the unpredicated one after it raise two interrupts");
    REQUIRE((pair.ledger.Pump() && pair.sink.interrupts == std::vector<std::uint32_t>{ kCallbackCpu, kCallbackCpu } &&
             pair.ledger.Snapshot().callbacksReleased == 2 && pair.failures.empty()));
    const std::vector<Write> expected{
        { kScratch + kScratchCallbackOffset, kCallback },
        { kScratch + kScratchParameterOffset, 0x88 },
        { kScratch + kScratchMaskOffset, 4 },
        { kScratch + kScratchCallbackOffset, kRetiredCallback },
        { kScratch + kScratchCallbackOffset, kCallback },
        { kScratch + kScratchParameterOffset, 0x99 },
        { kScratch + kScratchMaskOffset, 4 },
        { kScratch + kScratchCallbackOffset, kRetiredCallback },
        { kWriteback, 0x10 },
    };
    UNSCOPED_INFO("the two callbacks release in record order before RPTR");
    REQUIRE(pair.sink.Writes() == expected);
}

void testFailures()
{
    // A session failure reported through Fail, as the fence hook reports CPU fence mode.
    Harness injected(NativeDrawMode::Skip);
    injected.ledger.Fence(kBlock, 3, 0x40);
    injected.ledger.Kick(0x10);
    injected.ledger.Fence(kBlock, 5, 0x80);
    injected.ledger.Fail("cpu_fence_mode: G+0x2ABD bit 0x2", ProgressKind::Fence, 0x8269BCA8);
    injected.ledger.Kick(0x20);
    UNSCOPED_INFO("a failure even in skip mode lets only the span closed before it release");
    REQUIRE((injected.failures.size() == 1 && injected.ledger.Pump() &&
             injected.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x10 } }));
    UNSCOPED_INFO("the failing span and later work never release");
    REQUIRE((!injected.ledger.Pump() && injected.sink.Writes().size() == 3));

    Harness identity(NativeDrawMode::Skip);
    identity.ledger.Fence(kBlock + 0x1000, 3, 0x40);
    UNSCOPED_INFO("a fence block whose B+0x3C is not the writeback fails the session");
    REQUIRE((identity.failures.size() == 1 && identity.failures[0].detail.starts_with("identity_mismatch")));

    Harness late(NativeDrawMode::Skip);
    late.ledger.BeginRingEpoch();
    late.ledger.Fence(kBlock, 3, 0x40);
    late.ledger.RegisterWriteback(kWriteback + 0x40);
    UNSCOPED_INFO("a writeback registered after the fence is checked against it");
    REQUIRE((late.failures.size() == 1 && late.failures[0].detail.starts_with("identity_mismatch")));

    Harness threads(NativeDrawMode::Skip);
    threads.ledger.Fence(kBlock, 3, 0x40);
    std::thread other([&]
                      {
                          threads.ledger.Fence(kBlock, 5, 0x80);
                      });
    other.join();
    UNSCOPED_INFO("a second thread recording into one span fails the session");
    REQUIRE((threads.failures.size() == 1 && threads.failures[0].detail == "second_submit_thread"));
}

void testRingEpochReset()
{
    Harness h;
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    UNSCOPED_INFO("first epoch span releases");
    REQUIRE(h.ledger.Pump());
    h.ledger.GpuWait(kFlip, 1, 0x826A419C);
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Kick(0x20);
    UNSCOPED_INFO("a span waits on its guest word");
    REQUIRE(!h.ledger.Pump());
    const auto before = h.sink.Writes().size();
    UNSCOPED_INFO("the first epoch's fence block is known");
    REQUIRE(h.ledger.Snapshot().fenceBlock == kBlock);
    // 0x8269C8E0 drained and is about to free B and S2.
    h.ledger.CloseEpochWrites();
    UNSCOPED_INFO("closing the epoch forgets the old fence block");
    REQUIRE(h.ledger.Snapshot().fenceBlock == 0);
    h.sink.Set(kFlip, 1);
    UNSCOPED_INFO("no write for an earlier span starts after the epoch closes");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().size() == before));
    // A kick before the new writeback registration must not reach the freed block.
    h.ledger.Kick(0x30);
    UNSCOPED_INFO("a span between epoch close and re-registration writes no RPTR");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().size() == before && h.ledger.AwaitingWritebackRegistration() &&
             h.ledger.Snapshot().oldestRecord == "awaiting writeback registration"));
    h.ledger.RequestFence(9, kBlock);
    h.ledger.BeginRingEpoch();
    UNSCOPED_INFO("a new ring epoch shows no fence block until it reveals one");
    REQUIRE(h.ledger.Snapshot().fenceBlock == 0);
    constexpr std::uint32_t kNewBlock = 0x1FCA4000;
    h.ledger.RegisterWriteback(kNewBlock + kReadPointerOffset);
    h.ledger.Fence(kNewBlock, 7, 0x10);
    h.ledger.Kick(0x4);
    UNSCOPED_INFO("the new epoch releases against its own block");
    REQUIRE(h.ledger.Pump());
    const auto writes = h.sink.Writes();
    UNSCOPED_INFO("RPTR goes to the new writeback");
    REQUIRE((writes.size() == before + 3 && writes.back() == Write{ kNewBlock + kReadPointerOffset, 0x4 }));
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("the new epoch's fence record reveals its block");
    REQUIRE(snapshot.fenceBlock == kNewBlock);
    UNSCOPED_INFO("dropped spans are counted, not failed");
    REQUIRE((snapshot.ringEpoch == 2 && snapshot.spansDropped == 2 && h.failures.empty()));
    UNSCOPED_INFO("both abandoned spans are accounted as outstanding and abandoned, none settled");
    REQUIRE((snapshot.epochCloses == 3 && snapshot.epochClosesAbandoning == 2 && snapshot.epochOutstanding.spans == 2 &&
             snapshot.epochAbandoned.spans == 2 && snapshot.epochSettled.spans == 0));
    UNSCOPED_INFO("dropping spans without resolves discards no image");
    REQUIRE(h.draws.discarded.empty());
}

// Dropping a span discards its queued resolve images.
void testDropDiscardsImages()
{
    Harness h;
    h.ledger.GpuWait(kFlip, 1, 0x826A419C);
    h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    h.ledger.FinishResolve(2, false, false);
    h.ledger.Kick(0x10);
    h.ledger.Resolve(kFrontbufferResolveCall, 0x1E400000);
    h.ledger.FinishResolve(5, false, false);
    h.ledger.Kick(0x20);
    // A resolve still awaiting its copy words has no op mark yet.
    h.ledger.Resolve(kFrontbufferResolveCall, 0x1E500000);
    h.ledger.CloseEpochWrites();
    UNSCOPED_INFO("closing the epoch discards through the newest dropped resolve");
    REQUIRE(h.draws.discarded == std::vector<std::uint64_t>{ 5 });
    h.ledger.BeginRingEpoch();
    UNSCOPED_INFO("an epoch with no dropped resolve discards nothing");
    REQUIRE(h.draws.discarded.size() == 1);
    h.ledger.RegisterWriteback(kWriteback);
    h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    h.ledger.FinishResolve(8, false, false);
    h.ledger.Kick(0x30);
    h.ledger.BeginRingEpoch();
    UNSCOPED_INFO("a new ring epoch discards the spans it drops, without taking or failing");
    REQUIRE((h.draws.discarded == std::vector<std::uint64_t>{ 5, 8 } && h.draws.taken.empty() && h.failures.empty()));
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("every dropped resolve record is counted as abandoned");
    REQUIRE((snapshot.epochOutstanding.resolves == 4 && snapshot.epochAbandoned.resolves == 4 && snapshot.epochSettled.resolves == 0));
}

// An epoch close with nothing outstanding drained; host-completed effects apply
// in order and count as settled; the rest is abandoned and counted.
void testEpochCloseAccounting()
{
    Harness drained;
    drained.ledger.CloseEpochWrites();
    auto snapshot = drained.ledger.Snapshot();
    UNSCOPED_INFO("a close with nothing outstanding drained");
    REQUIRE((snapshot.epochCloses == 2 && snapshot.epochClosesAbandoning == 0 && snapshot.epochOutstanding.empty() &&
             snapshot.epochSettled.empty() && snapshot.epochAbandoned.empty() && !snapshot.closedFinal));

    const auto buildSpan = [](Harness& h)
    {
        h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
        h.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Callback(kScratch, kCallback, 0x77, 4, std::nullopt);
        h.ledger.Kick(0x10);
        h.ledger.Pump(); // flushes; the host fence is not complete yet
    };

    Harness settled;
    buildSpan(settled);
    settled.draws.completed = 1;
    settled.ledger.CloseEpochWrites();
    snapshot = settled.ledger.Snapshot();
    UNSCOPED_INFO("host-completed effects apply in record order, RPTR last");
    REQUIRE(settled.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 },
                                                         { kBlock, 3 },
                                                         { kScratch + kScratchCallbackOffset, kRetiredCallback },
                                                         { kWriteback, 0x10 } });
    UNSCOPED_INFO("the span and its callback are settled, nothing abandoned");
    REQUIRE((snapshot.epochClosesAbandoning == 0 && snapshot.epochOutstanding.spans == 1 && snapshot.epochOutstanding.callbacks == 1 &&
             snapshot.epochSettled.spans == 1 && snapshot.epochSettled.callbacks == 1 && snapshot.epochAbandoned.empty() &&
             snapshot.spansReleased == 1 && snapshot.spansDropped == 0 && settled.failures.empty()));

    Harness abandoned;
    buildSpan(abandoned);
    abandoned.ledger.CloseEpochWrites();
    snapshot = abandoned.ledger.Snapshot();
    UNSCOPED_INFO("host-incomplete effects are abandoned and counted");
    REQUIRE((snapshot.epochClosesAbandoning == 1 && snapshot.epochOutstanding.spans == 1 && snapshot.epochOutstanding.callbacks == 1 &&
             snapshot.epochSettled.empty() && snapshot.epochAbandoned.spans == 1 && snapshot.epochAbandoned.callbacks == 1 &&
             snapshot.spansDropped == 1 && abandoned.failures.empty()));
    abandoned.draws.completed = 1;
    UNSCOPED_INFO("nothing is written for the abandoned span, before or after the host completes");
    REQUIRE((!abandoned.ledger.Pump() && abandoned.sink.Writes().empty()));

    Harness unflushed;
    unflushed.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    unflushed.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    unflushed.ledger.Kick(0x10);
    unflushed.draws.completed = 1;
    unflushed.ledger.CloseEpochWrites();
    UNSCOPED_INFO("a span whose host work was never flushed is not settled by the close");
    REQUIRE((unflushed.draws.flushed.empty() && unflushed.sink.Writes().empty() && unflushed.ledger.Snapshot().epochAbandoned.spans == 1));

    // A callback delivery waits for a host thread, so the close applies the
    // prefix before it and abandons the rest.
    Harness delivery;
    delivery.ledger.Fence(kBlock, 3, 0x40);
    delivery.ledger.Callback(kScratch, kCallback, 0x77, 0, std::nullopt);
    delivery.ledger.Fence(kBlock, 5, 0x80);
    delivery.ledger.Kick(0x10);
    delivery.ledger.CloseEpochWrites();
    snapshot = delivery.ledger.Snapshot();
    UNSCOPED_INFO("only the effects before the callback delivery apply, and no interrupt is raised");
    REQUIRE((delivery.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 } } && delivery.sink.interrupts.empty()));
    UNSCOPED_INFO("the span and callback are abandoned");
    REQUIRE((snapshot.epochAbandoned.spans == 1 && snapshot.epochAbandoned.callbacks == 1 && snapshot.epochSettled.empty() && delivery.failures.empty()));

    // The settle pass never takes an image: a resolve at the front, and what follows
    // it, is abandoned and discarded.
    Harness image;
    image.draws.image = rerevved::gpu::guest_d3d::GuestResolveImage{ 0x1E3B0000, { 255 } };
    image.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    image.ledger.FinishResolve(1, false, false);
    image.ledger.Fence(kBlock, 3, 0x40);
    image.ledger.Kick(8);
    image.ledger.Pump();
    image.draws.completed = 1;
    image.ledger.CloseEpochWrites();
    snapshot = image.ledger.Snapshot();
    UNSCOPED_INFO("a resolve at the front is neither taken nor written, and nothing behind it applies");
    REQUIRE((image.draws.taken.empty() && image.sink.Writes().empty() && image.failures.empty() && image.draws.discarded == std::vector<std::uint64_t>{ 1 }));
    UNSCOPED_INFO("the span and its resolve are abandoned");
    REQUIRE((snapshot.epochAbandoned.spans == 1 && snapshot.epochAbandoned.resolves == 1 && snapshot.epochSettled.empty()));

    // A word the pass cannot write stops it and is counted, not reported as a session failure.
    Harness fault;
    fault.ledger.Fence(kBlock, 3, 0x40);
    fault.ledger.Kick(0x10);
    fault.sink.failWrites = true;
    fault.ledger.CloseEpochWrites();
    snapshot = fault.ledger.Snapshot();
    UNSCOPED_INFO("a failed guest write stops the settle, counted as a fault and an abandoned span");
    REQUIRE((snapshot.epochSettleFaults == 1 && snapshot.epochAbandoned.spans == 1 && snapshot.epochSettled.empty() && fault.failures.empty()));

    // Held images applied this epoch are retained outside every span.
    Harness retained;
    retained.draws.holds = { 2 };
    retained.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    retained.ledger.FinishResolve(2, false, false);
    retained.ledger.Kick(0x20);
    retained.draws.completed = 1;
    UNSCOPED_INFO("a held image releases its span");
    REQUIRE(retained.ledger.Pump());
    retained.ledger.CloseEpochWrites();
    snapshot = retained.ledger.Snapshot();
    UNSCOPED_INFO("a retained image keeps the close from reporting drained");
    REQUIRE((snapshot.epochOutstanding.images == 1 && snapshot.epochAbandoned.images == 1 && snapshot.epochClosesAbandoning == 1));
    retained.ledger.CloseEpochWrites();
    UNSCOPED_INFO("the image stays tracked across the epoch close");
    REQUIRE(retained.ledger.Snapshot().epochClosesAbandoning == 2);
    retained.ledger.Close();
    UNSCOPED_INFO("the final close still reports the retained image");
    REQUIRE(retained.ledger.Snapshot().finalAbandoned.images == 1);

    // Writing the held image through the gate retires it from the count.
    Harness written;
    written.draws.holds = { 2 };
    written.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    written.ledger.FinishResolve(2, false, false);
    written.ledger.Kick(0x20);
    written.draws.completed = 1;
    written.ledger.Pump();
    UNSCOPED_INFO("an image written through the gate and reported by its holder is no longer retained");
    REQUIRE((written.ledger.WithImageWrites([&](const GuestImageWriter& write)
                                            {
                                                write(rerevved::gpu::guest_d3d::GuestResolveImage{ 0x1E3B0000, { 1 } });
                                                written.draws.debt->Retire(2);
                                            }) &&
             (written.ledger.CloseEpochWrites(), written.ledger.Snapshot().epochOutstanding.images == 0)));

    // A deferred EndTiling fence waits in a side buffer, in no span.
    Harness deferred;
    deferred.ledger.Fence(kBlock, 5, 0x80, kSideBuffer);
    deferred.ledger.CloseEpochWrites();
    snapshot = deferred.ledger.Snapshot();
    UNSCOPED_INFO("a held deferred fence is outstanding and abandoned, so the close did not drain");
    REQUIRE((snapshot.epochOutstanding.held >= 1 && snapshot.epochAbandoned.held == snapshot.epochOutstanding.held && snapshot.epochClosesAbandoning == 1));

    // A held side-buffer callback is counted though no span holds it.
    Harness side;
    side.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, kSideBuffer);
    side.ledger.CloseEpochWrites();
    snapshot = side.ledger.Snapshot();
    UNSCOPED_INFO("a held side-buffer callback is outstanding and abandoned");
    REQUIRE((snapshot.epochOutstanding.callbacks == 1 && snapshot.epochAbandoned.callbacks == 1 && snapshot.epochClosesAbandoning == 1));

    // A replay pointer with no span is settled by the close's RPTR write.
    Harness replay;
    Worker  worker;
    replay.sink.handler = clearCpuBit;
    replay.ledger.BeginTiledList();
    replay.ledger.TiledSegment(kTile0, 0x10);
    startList(replay.ledger, kSideBuffer, 0x10);
    while (replay.ledger.Pump())
    {
    }
    worker.Submit(replay.ledger, kTile0, 0x10, 0x20);
    replay.ledger.CloseEpochWrites();
    snapshot = replay.ledger.Snapshot();
    UNSCOPED_INFO("a replay-only kick is counted and its RPTR lands before the close");
    REQUIRE((snapshot.epochOutstanding.replays == 1 && snapshot.epochSettled.replays == 1 && snapshot.epochAbandoned.empty() &&
             readPointers(replay.sink).back() == 0x20));

    // The same replay behind a span that cannot release is abandoned.
    Harness heldReplay;
    Worker  heldWorker;
    heldReplay.sink.handler = clearCpuBit;
    heldReplay.ledger.BeginTiledList();
    heldReplay.ledger.TiledSegment(kTile0, 0x10);
    heldReplay.ledger.GpuWait(kFlip, 1, 0x826A419C);
    startList(heldReplay.ledger, kSideBuffer, 0x10);
    heldWorker.Submit(heldReplay.ledger, kTile0, 0x10, 0x20);
    heldReplay.ledger.CloseEpochWrites();
    snapshot = heldReplay.ledger.Snapshot();
    UNSCOPED_INFO("a replay no span released is abandoned and nothing is written");
    REQUIRE((snapshot.epochAbandoned.replays == 1 && snapshot.epochAbandoned.spans >= 1 && heldReplay.sink.Writes().empty()));
}

// An epoch close never waits for a Pump, and a settle that throws still clears.
void testEpochCloseGuards()
{
    const auto callbackSpan = [](Harness& h)
    {
        h.ledger.Callback(kScratch, kCallback, 0x77, 0, std::nullopt);
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Kick(0x10);
    };

    Harness busy;
    callbackSpan(busy);
    std::latch entered(1), release(1);
    busy.sink.raising = [&]
    {
        entered.count_down();
        release.wait();
    };
    std::thread pump([&]
                     {
                         busy.ledger.Pump();
                     });
    entered.wait();
    busy.ledger.CloseEpochWrites();
    auto snapshot = busy.ledger.Snapshot();
    UNSCOPED_INFO("a close behind a Pump blocked in interrupt delivery skips the settle and still drops");
    REQUIRE((snapshot.epochSettleSkipped == 1 && snapshot.spansDropped == 1 && !snapshot.pending && snapshot.writebackPointer == 0));
    release.count_down();
    pump.join();
    UNSCOPED_INFO("the released Pump writes nothing for the dropped span");
    REQUIRE(busy.sink.Writes().size() == 3);

    Harness reentrant;
    callbackSpan(reentrant);
    int closes             = 0;
    reentrant.sink.raising = [&]
    {
        ++closes;
        reentrant.ledger.CloseEpochWrites();
    };
    UNSCOPED_INFO("a close from inside the Pump's own callback returns without waiting for itself");
    REQUIRE((!reentrant.ledger.Pump() && closes == 1));
    snapshot = reentrant.ledger.Snapshot();
    REQUIRE((snapshot.epochSettleSkipped == 1 && snapshot.spansDropped == 1 && !snapshot.pending));

    Harness thrown;
    thrown.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    thrown.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    thrown.ledger.Fence(kBlock, 3, 0x40);
    thrown.ledger.Kick(0x10);
    thrown.ledger.Pump();
    thrown.draws.throwCompleted = true;
    UNSCOPED_INFO("a throwing settle does not escape the close");
    REQUIRE_NOTHROW(thrown.ledger.CloseEpochWrites());
    thrown.draws.throwCompleted = false;
    snapshot                    = thrown.ledger.Snapshot();
    UNSCOPED_INFO("the old spans and writeback are cleared and the failure is counted");
    REQUIRE((snapshot.epochSettleFailed == 1 && snapshot.spansDropped == 1 && !snapshot.pending && snapshot.writebackPointer == 0 && snapshot.epochCloses == 2));
    thrown.draws.completed = 1;
    UNSCOPED_INFO("nothing is written afterwards");
    REQUIRE((!thrown.ledger.Pump() && thrown.sink.Writes().empty()));
}

// The final close counts the spans, callbacks and resolves it leaves unapplied.
void testFinalCloseAccounting()
{
    Harness h;
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Callback(kScratch, kCallback, 0x77, 0, std::nullopt);
    h.ledger.Kick(0x10);
    h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
    h.ledger.FinishResolve(1, false, false);
    h.ledger.Kick(0x20);
    UNSCOPED_INFO("nothing is final before the close");
    REQUIRE((!h.ledger.Snapshot().closedFinal && h.ledger.Snapshot().finalAbandoned.empty()));
    h.ledger.Close();
    h.ledger.Close();
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("pending spans are counted at the final close though dropped stays zero");
    REQUIRE((snapshot.closedFinal && snapshot.finalAbandoned.spans == 2 && snapshot.finalAbandoned.callbacks == 1 &&
             snapshot.finalAbandoned.resolves == 1 && snapshot.spansDropped == 0 && snapshot.pending));
    h.ledger.CloseEpochWrites();
    UNSCOPED_INFO("an epoch close after the final close counts nothing, but still clears the spans");
    REQUIRE((h.ledger.Snapshot().epochCloses == 1 && h.ledger.Snapshot().finalAbandoned.spans == 2 && h.ledger.Snapshot().spansDropped == 0 &&
             !h.ledger.Snapshot().pending));

    Harness idle;
    idle.ledger.Close();
    UNSCOPED_INFO("a final close with nothing outstanding drained");
    REQUIRE((idle.ledger.Snapshot().closedFinal && idle.ledger.Snapshot().finalAbandoned.empty()));
}

void testMidEpochFlush()
{
    Harness h;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(2, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Fence(kBlock, 11, 0x50);
    h.ledger.Kick(0x40);
    // The guest now waits on fence 11 before its VdSwap.
    h.ledger.Pump();
    UNSCOPED_INFO("the ledger asks for completion through the span's draws without a swap");
    REQUIRE(h.draws.flushed == std::vector<std::uint64_t>{ 2 });
    h.draws.completed = 1;
    UNSCOPED_INFO("the mid-epoch fence releases before any swap");
    REQUIRE((h.ledger.Pump() && h.sink.Writes()[1] == Write{ kBlock, 11 }));

    Harness later;
    later.draws.retries = 1;
    later.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    later.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    later.ledger.Kick(0x8);
    UNSCOPED_INFO("a flush that is not possible yet is retried, not failed");
    REQUIRE((!later.ledger.Pump() && later.draws.flushed.empty() && later.ledger.Snapshot().unowned.empty() &&
             later.ledger.Snapshot().oldestRecord == "awaiting draw flush: fixture_not_recorded" && later.failures.empty()));
    later.draws.completed = 1;
    UNSCOPED_INFO("the next poll flushes and releases");
    REQUIRE((later.ledger.Pump() && later.draws.flushed == std::vector<std::uint64_t>{ 1 }));

    Harness refused;
    refused.draws.refuse = true;
    refused.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    refused.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    refused.ledger.Kick(0x8);
    UNSCOPED_INFO("a refused flush leaves the span unowned");
    REQUIRE((!refused.ledger.Pump() && refused.sink.Writes().empty() &&
             refused.ledger.Snapshot().unowned == "draw_flush_failed: fixture_flush_refused" && refused.failures.size() == 1));

    Harness none(NativeDrawMode::Strict, false);
    none.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    none.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    none.ledger.Kick(0x8);
    UNSCOPED_INFO("admitted draws need a host completion");
    REQUIRE((!none.ledger.Pump() && none.ledger.Snapshot().unowned == "no_draw_completion"));
}

// Strict failure still releases earlier fully owned spans after guest waits.
void testFailureBoundary()
{
    Harness h;
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    h.ledger.GpuWait(kFlip, 1, 0x826A419C);
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Kick(0x20);
    h.ledger.Fence(kBlock, 7, 0xC0);
    h.ledger.Unmodeled(0x826A9CA8);
    h.ledger.Kick(0x30);
    UNSCOPED_INFO("the unmodeled record fails the strict session");
    REQUIRE(h.failures.size() == 1);
    UNSCOPED_INFO("the first span closed before the failure releases");
    REQUIRE((h.ledger.Pump() && h.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x10 } }));
    h.sink.Set(kFlip, 1);
    UNSCOPED_INFO("the second, fully owned, releases once its wait is met");
    REQUIRE((h.ledger.Pump() && h.sink.Writes().back() == Write{ kWriteback, 0x20 }));
    const auto released = h.sink.Writes().size();
    UNSCOPED_INFO("the failing span never releases");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().size() == released));
    UNSCOPED_INFO("the debt view names the failing record");
    REQUIRE(h.ledger.Snapshot().unowned == "unmodeled_emitter 0x826a9ca8");
}

// COHER_STATUS_HOST orders prior host work/effects and writes nothing.
void testCoherBarrier()
{
    Harness h;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(4, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Barrier(0x8269BC54);
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Kick(0x10);
    UNSCOPED_INFO("nothing after the barrier, or before it, applies while the draw is pending on the host");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty()));
    h.draws.completed = 1;
    UNSCOPED_INFO("the span releases once its draws host-complete");
    REQUIRE(h.ledger.Pump());
    UNSCOPED_INFO("the barrier writes nothing and keeps record order");
    REQUIRE(h.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kBlock + kCursorOffset, 0x80 }, { kBlock, 5 }, { kWriteback, 0x10 } });
    UNSCOPED_INFO("a barrier is modeled, not a failure");
    REQUIRE(h.failures.empty());

    Harness noDraws;
    noDraws.ledger.Barrier(0x8269BB94);
    noDraws.ledger.Kick(0x8);
    UNSCOPED_INFO("a flush with only a barrier releases at its kick in strict mode");
    REQUIRE((noDraws.ledger.Pump() && noDraws.sink.Writes() == std::vector<Write>{ { kWriteback, 0x8 } } && noDraws.failures.empty()));

    Harness waiter;
    UNSCOPED_INFO("no fence block is known before a fence or fence wait");
    REQUIRE(waiter.ledger.Snapshot().fenceBlock == 0);
    waiter.ledger.RequestFence(5, kBlock);
    const auto snapshot = waiter.ledger.Snapshot();
    UNSCOPED_INFO("a fence wait names the block the guest polls before any fence record");
    REQUIRE((snapshot.fenceRequested && snapshot.requestedFence == 5 && snapshot.fenceBlock == kBlock));
}

// After VdSwap, 0x826A4458 waits for draw fence, then releases fence/RPTR.
void testDisplayWait()
{
    Harness h;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(4, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Swap(0x1F6F8000);
    h.ledger.Barrier(0x826A44E0);
    h.ledger.Barrier(0x826A45C8);
    h.ledger.Fence(kBlock, 7, 0x40);
    h.ledger.Kick(0x10);
    UNSCOPED_INFO("the display waits release nothing before the draw host-completes");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty()));
    h.draws.completed = 1;
    UNSCOPED_INFO("the display waits write nothing and the later fence and RPTR release");
    REQUIRE((h.ledger.Pump() && h.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 7 }, { kWriteback, 0x10 } }));
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("display waits do not fail the strict session");
    REQUIRE((h.failures.empty() && !h.ledger.Failure() && snapshot.unmodeledEmitter == 0 && !snapshot.pending));
}

void testDrawVerdictPending()
{
    Harness h;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    // The draw's own flush kicked before its Original returned.
    h.ledger.Kick(0x10);
    UNSCOPED_INFO("a span holding a draw without its verdict waits");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty()));
    UNSCOPED_INFO("the debt view names the draw");
    REQUIRE(h.ledger.Snapshot().oldestRecord == "draw indexed_up from 0x82303e40 awaiting its verdict");
    h.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.draws.completed = 1;
    UNSCOPED_INFO("the verdict lands in the span where the draw began");
    REQUIRE((h.ledger.Pump() && h.draws.flushed == std::vector<std::uint64_t>{ 1 }));
}

// Detached draws retain spans until decided; abandoned draws fail.
void testDetachedDraw()
{
    Harness h;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    const auto draw = h.ledger.DetachDraw();
    UNSCOPED_INFO("the open draw detaches once");
    REQUIRE((draw && !h.ledger.DetachDraw()));
    h.ledger.Kick(0x10);
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(2, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    UNSCOPED_INFO("a span holding a detached draw waits, and a later draw does not abandon it");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty() && h.failures.empty()));
    std::thread decider([&]
                        {
                            h.ledger.FinishDraw(*draw, 1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
                        });
    decider.join();
    h.draws.completed = 2;
    UNSCOPED_INFO("the detached verdict lands in the span where the draw began");
    REQUIRE((h.ledger.Pump() && h.draws.flushed.size() == 1 && h.draws.flushed[0] == 1 && h.failures.empty()));
    h.ledger.FinishDraw(*draw, 1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    UNSCOPED_INFO("a settled detached draw is not settled again");
    REQUIRE(h.failures.empty());

    Harness abandoned;
    abandoned.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    const auto lost = abandoned.ledger.DetachDraw();
    UNSCOPED_INFO("the draw detaches");
    REQUIRE(lost.has_value());
    abandoned.ledger.AbandonDraw(*lost);
    UNSCOPED_INFO("an abandoned detached draw fails its span: " + (abandoned.failures.empty() ? std::string() : abandoned.failures[0].detail));
    REQUIRE((abandoned.failures.size() == 1 && abandoned.failures[0].detail.find("draw_abandoned") != std::string::npos));

    // A later span's strict failure leaves the earlier span releasable once
    // its detached draw reports.
    Harness failed;
    failed.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    const auto early = failed.ledger.DetachDraw();
    failed.ledger.Kick(0x10);
    failed.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    failed.ledger.FinishDraw(2, NativeDrawHook::IndexedUp, kCaller, NativeDrawReason::NoNativeRoute);
    UNSCOPED_INFO("the later draw fails the session");
    REQUIRE((early && failed.failures.size() == 1));
    failed.ledger.FinishDraw(*early, 1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    failed.draws.completed = 1;
    UNSCOPED_INFO("a detached draw before the failing span still settles and its span releases");
    REQUIRE((failed.ledger.Pump() && failed.draws.flushed.size() == 1 && failed.draws.flushed[0] == 1 && failed.failures.size() == 1));
}

void testCloseDuringInterrupt()
{
    Harness                 h;
    std::mutex              gate;
    std::condition_variable changed;
    bool                    entered = false, closed = false;
    h.sink.raising = [&]
    {
        std::unique_lock lock(gate);
        entered = true;
        changed.notify_all();
        changed.wait(lock, [&]
                     {
                         return closed;
                     });
    };
    h.sink.handler = clearCpuBit;
    h.ledger.Callback(kScratch, kCallback, 0x77, 0, std::nullopt);
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x8);
    std::thread pump([&]
                     {
                         h.ledger.Pump();
                     });
    {
        std::unique_lock lock(gate);
        changed.wait(lock, [&]
                     {
                         return entered;
                     });
    }
    const auto before = h.sink.Writes().size();
    h.ledger.Close();
    {
        std::lock_guard lock(gate);
        closed = true;
    }
    changed.notify_all();
    pump.join();
    UNSCOPED_INFO("no write starts after Close, even for a span mid-callback");
    REQUIRE((before == 3 && h.sink.Writes().size() == before));
    UNSCOPED_INFO("a closed ledger never releases");
    REQUIRE(!h.ledger.Pump());
}

// Undelivered source-1 interrupts keep spans pending; delivery restores order.
void testUndeliveredInterrupt()
{
    for (const auto result : { InterruptResult::NoHandler, InterruptResult::Stopped })
        for (const std::uint32_t flags : { 0U, 2U })
        {
            Harness h;
            h.sink.handler      = clearCpuBit;
            h.sink.forcedResult = result;
            h.ledger.Fence(kBlock, 3, 0x40);
            h.ledger.Kick(0x10);
            h.ledger.Callback(kScratch, kCallback, 0x1234, flags, std::nullopt);
            h.ledger.Fence(kBlock, 5, 0x80);
            h.ledger.Kick(0x20);
            h.ledger.Fence(kBlock, 7, 0xC0);
            h.ledger.Kick(0x30);
            UNSCOPED_INFO("the earlier fully owned span releases while the callback span is pending");
            REQUIRE(h.ledger.Pump());
            for (int i = 0; i < 3; ++i)
            {
                UNSCOPED_INFO("an undelivered interrupt releases nothing");
                REQUIRE(!h.ledger.Pump());
            }
            const std::vector<Write> held{
                { kBlock + kCursorOffset, 0x40 },
                { kBlock, 3 },
                { kWriteback, 0x10 },
                { kScratch + kScratchCallbackOffset, kCallback },
                { kScratch + kScratchParameterOffset, 0x1234 },
                { kScratch + kScratchMaskOffset, kCallbackMask },
            };
            UNSCOPED_INFO("only the earlier span and the callback slot stores are written: no retirement, fence or RPTR");
            REQUIRE(h.sink.Writes() == held);
            UNSCOPED_INFO("each pump retries the interrupt once");
            REQUIRE(h.sink.interrupts.size() == 4);
            const auto snapshot = h.ledger.Snapshot();
            UNSCOPED_INFO("an undelivered interrupt is pending debt, not a release and not a failure");
            REQUIRE((snapshot.spansReleased == 1 && snapshot.callbacksReleased == 0 && snapshot.pending && h.failures.empty()));

            h.sink.forcedResult.reset();
            UNSCOPED_INFO("the delivered interrupt releases the held and later spans");
            REQUIRE(h.ledger.Pump());
            auto expected = held;
            if (flags == 0)
                expected.push_back({ kScratch + kScratchCallbackOffset, kRetiredCallback });
            expected.insert(expected.end(),
                            {
                                { kBlock + kCursorOffset, 0x80 },
                                { kBlock, 5 },
                                { kWriteback, 0x20 },
                                { kBlock + kCursorOffset, 0xC0 },
                                { kBlock, 7 },
                                { kWriteback, 0x30 },
                            });
            UNSCOPED_INFO("slot stores stay single; the retirement, fence and RPTR follow the delivery in order");
            REQUIRE((h.sink.Writes() == expected && h.sink.interrupts.size() == 5 && h.ledger.Snapshot().callbacksReleased == 1 && h.failures.empty()));
        }
}

// Closing the ledger prevents every owed guest write, even after completion.
void testCloseWithWorkInFlight()
{
    constexpr std::uint32_t destination = 0x1E3B0000;
    Harness                 h;
    h.sink.handler = clearCpuBit;
    h.draws.image  = rerevved::gpu::guest_d3d::GuestResolveImage{ destination, { 255 } };
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(7, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Resolve(kFrontbufferResolveCall, destination);
    h.ledger.FinishResolve(8, false, false);
    h.ledger.Callback(kScratch, kCallback, 0x1234, 0, std::nullopt);
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Kick(0x20);
    UNSCOPED_INFO("the earlier span releases");
    REQUIRE(h.ledger.Pump());
    for (int i = 0; i < 3; ++i)
    {
        UNSCOPED_INFO("the span waits for its host work");
        REQUIRE(!h.ledger.Pump());
    }
    const std::vector<Write> earlier{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x10 } };
    UNSCOPED_INFO("the open host work holds every effect of its span");
    REQUIRE((h.sink.Writes() == earlier && h.draws.flushed == std::vector<std::uint64_t>{ 8 }));

    h.ledger.Close();
    h.draws.completed = 100;
    UNSCOPED_INFO("a closed ledger releases nothing once the host completes");
    REQUIRE(!h.ledger.Pump());
    UNSCOPED_INFO("no callback, image, fence or RPTR is written after the close, and the close is no failure");
    REQUIRE((h.sink.Writes() == earlier && h.sink.interrupts.empty() && h.sink.imageBytes.empty() && h.draws.taken.empty() && h.draws.written.empty() &&
             h.failures.empty()));
}

// Missing worker submits drop callbacks, fence and later RPTR writes.
void testMissingWorkerSubmit()
{
    Harness h;
    Worker  worker;
    h.sink.handler = clearCpuBit;
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
    h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, kSideBuffer);
    h.ledger.Fence(kBlock, 9, 0x80, kEndFence);
    h.ledger.Defer(kCoher, 0x10);
    h.ledger.Defer(kSideBuffer, 0x20);
    h.ledger.Defer(kEndFence, 0x8);
    h.ledger.Fence(kBlock, 11, 0xC0);
    h.ledger.Kick(0x30);
    UNSCOPED_INFO("the span before the bracket releases");
    REQUIRE(h.ledger.Pump());
    for (int i = 0; i < 3; ++i)
    {
        UNSCOPED_INFO("the bracket holds without its worker submits");
        REQUIRE(!h.ledger.Pump());
    }
    const std::vector<Write> earlier{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x10 } };
    const auto               snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("no callback, fence or RPTR is fabricated, and the later kick's fence and RPTR wait behind the bracket");
    REQUIRE((h.sink.Writes() == earlier && h.sink.interrupts.empty() && snapshot.callbacksReleased == 0 && snapshot.spansReleased == 1 &&
             snapshot.deferredSpans == 3 && h.failures.empty()));

    h.ledger.Close();
    UNSCOPED_INFO("closing drops the bracket without writing");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes() == earlier));
    worker.Submit(h.ledger, kCoher, 0x10, 0x10);
    worker.Submit(h.ledger, kSideBuffer, 0x20, 0x18);
    worker.Submit(h.ledger, kEndFence, 0x8, 0x20);
    UNSCOPED_INFO("a worker submit after the close writes nothing");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes() == earlier && h.sink.interrupts.empty()));
}

// 0x826A9BA0: B+0x40..0x5F counters rise; other addresses fail.
void testGpuTimestamp()
{
    Harness h;
    h.ledger.GpuTimestamp(kBlock + kTimestampOffset + 4, kBlock);
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.GpuTimestamp(kBlock + kTimestampOffset + 8, kBlock);
    UNSCOPED_INFO("a timestamp waits for its kick");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty()));
    h.ledger.Kick(0x10);
    UNSCOPED_INFO("a timestamp span releases at its kick");
    REQUIRE((h.ledger.Pump() && h.failures.empty()));
    UNSCOPED_INFO("timestamps write increasing nonzero values in record order before RPTR");
    REQUIRE(h.sink.Writes() == std::vector<Write>{ { kBlock + 0x44, 1 }, { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kBlock + 0x48, 2 }, { kWriteback, 0x10 } });

    for (const std::uint32_t address : { kBlock + 0x3C, kBlock + kTimestampEnd, kBlock + 0x42 })
    {
        Harness outside(NativeDrawMode::Skip);
        outside.ledger.GpuTimestamp(address, kBlock);
        outside.ledger.Kick(0x10);
        const auto expected = std::format("timestamp_address_outside_block {:#010x}", address);
        UNSCOPED_INFO("a timestamp outside B+0x40..0x5F fails the session even in skip mode: " + expected);
        REQUIRE((outside.failures.size() == 1 && outside.failures[0].detail == expected && outside.failures[0].address == 0x826A9BDC &&
                 !outside.ledger.Pump() && outside.sink.Writes().empty()));
    }
}

// G+0x2B00 defers a kick until worker submit; later spans queue behind it.
void testDeferredKick()
{
    Harness h;
    Worker  worker;
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    h.ledger.Fence(kBlock, 5, 0x80);
    h.ledger.Defer(kNextFrame, 0x20);
    h.ledger.Fence(kBlock, 7, 0xC0);
    h.ledger.Defer(kNextFrame + 0x1000, 0x30);
    UNSCOPED_INFO("the directly kicked span releases, the deferred one holds");
    REQUIRE((h.ledger.Pump() && !h.ledger.Pump()));
    UNSCOPED_INFO("no deferred fence is written before its submit");
    REQUIRE(h.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x10 } });
    const auto held = h.ledger.Snapshot();
    UNSCOPED_INFO("the debt view names the deferred segment");
    REQUIRE((held.oldestRecord == "awaiting worker submit 0x00140000" && !held.oldestClosed && held.deferredSpans == 2));

    worker.Submit(h.ledger, kNextFrame, 0x20, 0x40);
    UNSCOPED_INFO("the worker submit releases the deferred fence with the worker's WPTR");
    REQUIRE((h.ledger.Pump() && h.sink.Writes().size() == 6 && h.sink.Writes()[4] == Write{ kBlock, 5 } &&
             h.sink.Writes()[5] == Write{ kWriteback, 0x40 }));
    worker.Submit(h.ledger, kNextFrame + 0x1000, 0x30, 0x50);
    UNSCOPED_INFO("the next deferred span follows in order");
    REQUIRE((h.ledger.Pump() && h.sink.Writes().back() == Write{ kWriteback, 0x50 } && h.failures.empty()));
}

// Worker kicks keep main spans open; tiled replays let RPTR pass host-only IBs.
void testReplayKicks()
{
    Harness h;
    Worker  worker;
    h.sink.handler = clearCpuBit;
    h.ledger.BeginTiledList();
    h.ledger.TiledSegment(kTile0, 0x10);
    startList(h.ledger, kSideBuffer, 0x10);
    while (h.ledger.Pump())
    {
    }
    const auto started = h.sink.Writes();
    h.ledger.Fence(kBlock, 3, 0x40);
    worker.Submit(h.ledger, kTile0, 0x10, 0x20);
    UNSCOPED_INFO("a replay kick writes only RPTR and leaves the open span's fence unwritten");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().size() == started.size() + 1 && h.sink.Writes().back() == Write{ kWriteback, 0x20 }));
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("the main span stays open");
    REQUIRE((snapshot.replaySubmits == 1 && snapshot.oldestRecord == "awaiting CP_RB_WPTR kick"));
    h.ledger.Kick(0x30);
    auto expected = started;
    expected.insert(expected.end(), { { kWriteback, 0x20 }, { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x30 } });
    UNSCOPED_INFO("the main kick releases the fence");
    REQUIRE((h.ledger.Pump() && h.sink.Writes() == expected));

    // The active list stays replayable however many lists BeginTiling starts after it.
    h.ledger.BeginTiledList();
    h.ledger.BeginTiledList();
    worker.Submit(h.ledger, kTile0, 0x10, 0x34);
    UNSCOPED_INFO("a segment of the active list is a replay behind two newer lists");
    REQUIRE((h.failures.empty() && h.ledger.Snapshot().replaySubmits == 2 && h.ledger.Snapshot().maxTiledLists == 3));

    // RPTR never passes a replay kicked after a span that is still held.
    Harness held;
    Worker  heldWorker;
    held.sink.handler = clearCpuBit;
    held.ledger.BeginTiledList();
    held.ledger.TiledSegment(kTile0, 0x10);
    held.ledger.GpuWait(kFlip, 1, 0x826A419C);
    startList(held.ledger, kSideBuffer, 0x10);
    held.ledger.Defer(kEndFence, 0x8);
    heldWorker.Submit(held.ledger, kTile0, 0x10, 0x20);
    UNSCOPED_INFO("a replay after a held span writes no RPTR");
    REQUIRE((!held.ledger.Pump() && held.sink.Writes().empty()));
    held.sink.Set(kFlip, 1);
    while (held.ledger.Pump())
    {
    }
    UNSCOPED_INFO("RPTR reaches the replay after the earlier span released");
    REQUIRE(readPointers(held.sink) == std::vector<std::uint32_t>{ 0x10, 0x20 });
    heldWorker.Submit(held.ledger, kEndFence, 0x8, 0x28);
    UNSCOPED_INFO("the deferred span follows");
    REQUIRE((held.ledger.Pump() && readPointers(held.sink).back() == 0x28 && held.failures.empty()));
}

// Each worker-model failure fails the session in either draw mode.
void testReplayFailures()
{
    const auto failed = [](Harness& h, const std::string& detail)
    {
        return h.failures.size() == 1 && h.failures[0].detail == detail;
    };

    Harness unknown(NativeDrawMode::Skip);
    Worker  worker;
    worker.Submit(unknown.ledger, kTile1, 0x10, 0x20);
    UNSCOPED_INFO("an unknown worker submit fails");
    REQUIRE(failed(unknown, "replay_submit_unmatched 0x00120000 dwords 16, none deferred"));

    Harness order(NativeDrawMode::Skip);
    order.ledger.Defer(kEndFence, 0x8);
    order.ledger.Defer(kNextFrame, 0x20);
    worker.Submit(order.ledger, kNextFrame, 0x20, 0x20);
    UNSCOPED_INFO("a deferred segment submitted out of order fails and holds");
    REQUIRE((failed(order, "replay_submit_unmatched 0x00140000 dwords 32, oldest deferred 0x00130000 dwords 8") && !order.ledger.Pump()));

    Harness size(NativeDrawMode::Skip);
    size.ledger.Defer(kEndFence, 0x8);
    worker.Submit(size.ledger, kEndFence, 0x9, 0x20);
    UNSCOPED_INFO("a deferred size mismatch fails");
    REQUIRE(failed(size, "replay_submit_unmatched 0x00130000 dwords 9, oldest deferred 0x00130000 dwords 8"));

    Harness unattributed(NativeDrawMode::Skip);
    worker.Run([&]
               {
                   unattributed.ledger.MarkReplayThread();
                   unattributed.ledger.Kick(0x20);
               });
    UNSCOPED_INFO("a worker kick without a submit fails");
    REQUIRE(failed(unattributed, "worker_kick_unattributed 0x00000020"));

    Harness unkicked(NativeDrawMode::Skip);
    worker.Run([&]
               {
                   unkicked.ledger.ReplaySubmit(kTile0, 0x10, 0x826AB890);
                   unkicked.ledger.ReplaySubmit(kTile1, 0x10, 0x826AB890);
               });
    UNSCOPED_INFO("a second submit before a kick fails");
    REQUIRE(failed(unkicked, "replay_submit_unkicked 0x00110000"));

    for (const auto kind : { ProgressKind::Fence, ProgressKind::ScratchWrite, ProgressKind::GpuWait, ProgressKind::Unmodeled, ProgressKind::Callback })
    {
        Harness tiled(NativeDrawMode::Skip);
        tiled.ledger.TiledProgress(kind, 0x8269BCA8);
        UNSCOPED_INFO("progress while tiling fails");
        REQUIRE(failed(tiled, std::format("tiled_progress_{} at 0x8269bca8", ProgressKindName(kind))));
    }

    Harness fence(NativeDrawMode::Skip);
    worker.Run([&]
               {
                   fence.ledger.MarkReplayThread();
                   fence.ledger.Fence(kBlock, 3, 0x40);
               });
    UNSCOPED_INFO("a fence on the worker thread fails");
    REQUIRE(failed(fence, "progress_on_replay_thread fence at 0x8269bca8"));
    for (const auto& [name, record] : std::vector<std::pair<std::string, std::function<void(CompletionLedger&)>>>{
             { "deferred_kick at 0x8269bde8", [](CompletionLedger& ledger)
               {
                   ledger.Defer(kEndFence, 0x8);
               } },
             { "tiled_segment at 0x8269c4e8", [](CompletionLedger& ledger)
               {
                   ledger.TiledSegment(kTile0, 0x10);
               } },
             { "unmodeled at 0x826ab268", [](CompletionLedger& ledger)
               {
                   ledger.TiledProgress(ProgressKind::Unmodeled, 0x826AB268);
               } },
         })
    {
        Harness on(NativeDrawMode::Skip);
        worker.Run([&]
                   {
                       on.ledger.MarkReplayThread();
                       record(on.ledger);
                   });
        UNSCOPED_INFO("a worker-thread record fails: " + name);
        REQUIRE(failed(on, "progress_on_replay_thread " + name));
    }

    Harness notSubmitted(NativeDrawMode::Skip);
    notSubmitted.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    notSubmitted.ledger.DirectSubmit(kSideBuffer, 0x20);
    notSubmitted.ledger.Kick(0x10);
    notSubmitted.ledger.Fence(kBlock, 10, 0x80);
    UNSCOPED_INFO("a record before the EndTiling fence buffer is submitted fails");
    REQUIRE(failed(notSubmitted, "end_tiling_buffer_not_submitted 0x00130000"));

    Harness unattributedMain(NativeDrawMode::Skip);
    unattributedMain.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    unattributedMain.ledger.Kick(0x10);
    UNSCOPED_INFO("a main kick without its submit fails while a side buffer is held");
    REQUIRE(failed(unattributedMain, "main_kick_unattributed 0x00000010"));

    Harness firstPass(NativeDrawMode::Skip);
    firstPass.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
    firstPass.ledger.Swap(0x1F000000);
    UNSCOPED_INFO("a first-pass callback still held at VdSwap fails");
    REQUIRE(failed(firstPass, "first_pass_callback_not_submitted"));

    Harness directUnkicked(NativeDrawMode::Skip);
    directUnkicked.ledger.DirectSubmit(kCoher, 0x10);
    directUnkicked.ledger.DirectSubmit(kSideBuffer, 0x20);
    UNSCOPED_INFO("a second direct submit before a kick fails");
    REQUIRE(failed(directUnkicked, "direct_submit_unkicked 0x00160000"));

    // A Silent direct submit has no kick: its host-only seal takes the pending record, so a
    // later direct submit is no unkicked one, and seals the work before it.
    Harness silent(NativeDrawMode::Skip);
    silent.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    silent.ledger.DirectSubmit(kEndFence, 0x20);
    silent.ledger.SilentSubmit();
    silent.ledger.DirectSubmit(kCoher, 0x10);
    silent.ledger.Kick(0x10);
    silent.ledger.Fence(kBlock, 10, 0x80);
    UNSCOPED_INFO("a sealed Silent submit leaves no unkicked record and no held buffer: " + failureDetail(silent.failures));
    REQUIRE(silent.failures.empty());
    silent.ledger.SilentSubmit();
    UNSCOPED_INFO("a seal with nothing pending is a no-op");
    REQUIRE(silent.failures.empty());

    // The draws before a Silent submit retire once host completion reaches them, with no
    // later Kick: the held end-fence record is carried by the sealed span, RPTR is not written.
    Harness sealed(NativeDrawMode::Skip);
    sealed.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    sealed.ledger.FinishDraw(7, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    sealed.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    sealed.ledger.DirectSubmit(kEndFence, 0x20);
    sealed.ledger.SilentSubmit();
    for (int i = 0; i < 3; ++i)
        sealed.ledger.Pump();
    UNSCOPED_INFO("a sealed span flushes its draws and releases nothing while host completion is below its target");
    REQUIRE((sealed.sink.Writes().empty() && sealed.draws.flushed == std::vector<std::uint64_t>{ 7 }));
    UNSCOPED_INFO("the sealed span is the closed oldest span");
    REQUIRE((sealed.ledger.Snapshot().pending && sealed.ledger.Snapshot().oldestClosed));
    sealed.draws.completed = 1;
    UNSCOPED_INFO("the sealed span retires when host completion reaches it, with no Kick");
    REQUIRE(sealed.ledger.Pump());
    UNSCOPED_INFO("the sealed span writes its fence words and no RPTR");
    REQUIRE(sealed.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 }, { kBlock + kFenceOffset, 9 } });
    UNSCOPED_INFO("the sealed span released and nothing else waits: " + failureDetail(sealed.failures));
    REQUIRE((!sealed.ledger.Snapshot().pending && sealed.ledger.Snapshot().spansReleased == 1 && sealed.failures.empty()));
    sealed.ledger.DirectSubmit(kCoher, 0x10);
    sealed.ledger.Kick(0x10);
    UNSCOPED_INFO("a direct submit and kick after the seal are ordinary");
    REQUIRE(sealed.failures.empty());

    // A buffer the worker replayed in the active list was reused for a deferred
    // segment; submitting it ahead of the older deferral is not a replay.
    Harness reused(NativeDrawMode::Skip);
    reused.ledger.BeginTiledList();
    reused.ledger.TiledSegment(kTile0, 0x10);
    startList(reused.ledger, kSideBuffer, 0x10);
    while (reused.ledger.Pump())
    {
    }
    reused.ledger.BeginTiledList();
    reused.ledger.Defer(kEndFence, 0x8);
    reused.ledger.Defer(kTile0, 0x10);
    const auto reusedWrites = reused.sink.Writes();
    worker.Submit(reused.ledger, kTile0, 0x10, 0x20);
    UNSCOPED_INFO("a deferred segment that is also a tiled segment of the active list is never taken for a replay");
    REQUIRE((failed(reused, "replay_submit_unmatched 0x00110000 dwords 16, oldest deferred 0x00130000 dwords 8") && reused.ledger.Snapshot().replaySubmits == 0 &&
             !reused.ledger.Pump() && reused.sink.Writes() == reusedWrites));

    // The oldest deferral reuses an active list's tiled address with another
    // size; a submit with the tiled size is neither that deferral nor a replay.
    Harness resized(NativeDrawMode::Skip);
    resized.ledger.BeginTiledList();
    resized.ledger.TiledSegment(kTile0, 0x10);
    startList(resized.ledger, kSideBuffer, 0x10);
    while (resized.ledger.Pump())
    {
    }
    resized.ledger.Defer(kTile0, 0x20);
    const auto resizedWrites = resized.sink.Writes();
    worker.Submit(resized.ledger, kTile0, 0x10, 0x20);
    UNSCOPED_INFO("a submit naming the oldest deferral's address with a tiled size is never a replay");
    REQUIRE((failed(resized, "replay_submit_unmatched 0x00110000 dwords 16, oldest deferred 0x00110000 dwords 32") &&
             resized.ledger.Snapshot().replaySubmits == 0 && !resized.ledger.Pump() && resized.sink.Writes() == resizedWrites));

    // The worker replays a list only after its callback buffer was submitted.
    Harness unstarted(NativeDrawMode::Skip);
    unstarted.ledger.BeginTiledList();
    unstarted.ledger.TiledSegment(kTile0, 0x10);
    worker.Submit(unstarted.ledger, kTile0, 0x10, 0x20);
    UNSCOPED_INFO("a list whose callback buffer was not submitted is not replayed");
    REQUIRE((failed(unstarted, "replay_submit_inactive_list 0x00110000 dwords 16, list 1 active none") && unstarted.ledger.Snapshot().replaySubmits == 0));

    // A newer list waits for its own callback buffer while an older one is active.
    Harness later(NativeDrawMode::Skip);
    later.ledger.BeginTiledList();
    later.ledger.TiledSegment(kTile0, 0x10);
    startList(later.ledger, kSideBuffer, 0x10);
    later.ledger.BeginTiledList();
    later.ledger.TiledSegment(kTile1, 0x20);
    worker.Submit(later.ledger, kTile1, 0x20, 0x20);
    UNSCOPED_INFO("a newer list is not replayed before it starts");
    REQUIRE(failed(later, "replay_submit_inactive_list 0x00120000 dwords 32, list 2 active 1"));

    // Starting a list retires every older one.
    Harness retired(NativeDrawMode::Skip);
    retired.ledger.BeginTiledList();
    retired.ledger.TiledSegment(kTile0, 0x10);
    startList(retired.ledger, kSideBuffer, 0x10);
    retired.ledger.BeginTiledList();
    retired.ledger.TiledSegment(kTile1, 0x20);
    startList(retired.ledger, kSideBuffer + 0x1000, 0x18);
    worker.Submit(retired.ledger, kTile1, 0x20, 0x20);
    worker.Submit(retired.ledger, kTile0, 0x10, 0x24);
    UNSCOPED_INFO("a segment of a list retired by a later start is unmatched");
    REQUIRE((failed(retired, "replay_submit_unmatched 0x00110000 dwords 16, none deferred") && retired.ledger.Snapshot().replaySubmits == 1 &&
             retired.ledger.Snapshot().tiledListsStarted == 2));

    Harness unlisted(NativeDrawMode::Skip);
    unlisted.ledger.TiledSegment(kTile0, 0x10);
    UNSCOPED_INFO("a tiled segment before BeginTiling fails");
    REQUIRE((failed(unlisted, "tiled_segment_without_list 0x00110000") && unlisted.failures[0].address == 0x8269C4E8));
}

// EndTiling kicks wait for worker submission; fences own buffers.
void testEndTilingSubmissions()
{
    // Pumped between every main kick: nothing raises before the callback buffer's kick.
    Harness direct;
    direct.sink.handler = clearCpuBit;
    direct.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
    direct.ledger.Barrier(0x8269BC54);
    direct.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, kSideBuffer);
    direct.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    direct.ledger.DirectSubmit(kCoher, 0x10);
    direct.ledger.Kick(0x10);
    UNSCOPED_INFO("the COHER kick raises neither worker-kick callback");
    REQUIRE((direct.ledger.Pump() && direct.sink.Writes() == std::vector<Write>{ { kWriteback, 0x10 } } && direct.sink.interrupts.empty()));
    direct.ledger.DirectSubmit(kSideBuffer, 0x20);
    direct.ledger.Kick(0x18);
    UNSCOPED_INFO("the callback buffer's kick releases both callbacks in record order");
    REQUIRE((direct.ledger.Pump() && direct.sink.interrupts.size() == 2 && direct.sink.Writes().back() == Write{ kWriteback, 0x18 } &&
             direct.ledger.Snapshot().callbacksReleased == 2));
    // The worker already finished, so 0x8269BD98 submits the fence buffer directly.
    const auto before = direct.sink.Writes().size();
    direct.ledger.DirectSubmit(kEndFence, 0x8);
    direct.ledger.Kick(0x20);
    UNSCOPED_INFO("a directly submitted fence buffer releases its fence");
    REQUIRE((direct.ledger.Pump() && direct.sink.Writes().size() == before + 3 && direct.sink.Writes()[before + 1] == Write{ kBlock, 9 } &&
             direct.sink.Writes().back() == Write{ kWriteback, 0x20 } && direct.failures.empty()));

    // A worker still running from the previous frame: all three buffers are deferred.
    Harness deferred;
    Worker  worker;
    deferred.sink.handler = clearCpuBit;
    deferred.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
    deferred.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, kSideBuffer);
    deferred.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    deferred.ledger.Defer(kCoher, 0x10);
    deferred.ledger.Defer(kSideBuffer, 0x20);
    deferred.ledger.Defer(kEndFence, 0x8);
    UNSCOPED_INFO("deferred side buffers hold their records");
    REQUIRE((!deferred.ledger.Pump() && deferred.sink.Writes().empty()));
    worker.Submit(deferred.ledger, kCoher, 0x10, 0x10);
    worker.Submit(deferred.ledger, kSideBuffer, 0x20, 0x18);
    while (deferred.ledger.Pump())
    {
    }
    UNSCOPED_INFO("the callbacks release with the deferred callback buffer; the fence waits for its own");
    REQUIRE((deferred.sink.interrupts.size() == 2 && deferred.sink.Writes().back() == Write{ kWriteback, 0x18 } &&
             deferred.ledger.Snapshot().oldestRecord == "awaiting worker submit 0x00130000"));
    worker.Submit(deferred.ledger, kEndFence, 0x8, 0x20);
    UNSCOPED_INFO("the deferred fence buffer follows");
    REQUIRE((deferred.ledger.Pump() && deferred.sink.Writes().back() == Write{ kWriteback, 0x20 } && deferred.failures.empty()));
}

// Replay marks end with their thread, including when its ID is reused.
void testReplayMarkLifetime()
{
    Harness h;
    {
        Worker worker;
        worker.Run([&]
                   {
                       h.ledger.MarkReplayThread();
                   });
    }
    for (std::uint32_t i = 0; i < 64 && h.failures.empty(); ++i)
    {
        std::thread recorder([&]
                             {
                                 h.ledger.Fence(kBlock, i, 0x40);
                                 h.ledger.Kick(0x10 + i);
                             });
        recorder.join();
    }
    UNSCOPED_INFO("threads after an exited worker record progress");
    REQUIRE(h.failures.empty());
}

// Worker replay submits deferred EndTiling buffers after replaying tiles.
void testTiledFrame()
{
    Harness h;
    Worker  worker;
    h.sink.handler    = clearCpuBit;
    h.draws.completed = 100;

    h.ledger.BeginTiledList();
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.TiledSegment(kTile0, 0x10);
    h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
    h.ledger.TiledSegment(kTile1, 0x20);
    // 0x826AC218 records the COHER barrier, the worker-kick callback and the
    // fence into side buffers, then kicks COHER and the callback directly.
    h.ledger.Barrier(0x8269BC54);
    h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, kSideBuffer);
    h.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    // Each kick is pumped before the next, as the completion thread may.
    h.ledger.DirectSubmit(kCoher, 0x10);
    h.ledger.Kick(0x10);
    while (h.ledger.Pump())
    {
    }
    UNSCOPED_INFO("no worker-kick callback raises at the COHER kick");
    REQUIRE((h.sink.Writes() == std::vector<Write>{ { kWriteback, 0x10 } } && h.sink.interrupts.empty()));
    h.ledger.DirectSubmit(kSideBuffer, 0x20);
    h.ledger.Kick(0x18);
    while (h.ledger.Pump())
    {
    }
    h.ledger.Defer(kEndFence, 0x8);
    // The next frame's first segment is deferred behind it.
    h.ledger.Fence(kBlock, 10, 0x80);
    h.ledger.Defer(kNextFrame, 0x20);

    while (h.ledger.Pump())
    {
    }
    const std::vector<Write> started{
        { kWriteback, 0x10 },
        { kScratch + kScratchCallbackOffset, kWorkerKick },
        { kScratch + kScratchParameterOffset, 0x5000 },
        { kScratch + kScratchMaskOffset, 4 },
        { kScratch + kScratchCallbackOffset, kRetiredCallback },
        { kScratch + kScratchCallbackOffset, kWorkerKick },
        { kScratch + kScratchParameterOffset, 0x5000 },
        { kScratch + kScratchMaskOffset, 4 },
        { kScratch + kScratchCallbackOffset, kRetiredCallback },
        { kWriteback, 0x18 },
    };
    UNSCOPED_INFO("both worker-kick callbacks raise before any worker submit; the EndTiling fence waits for it");
    REQUIRE((h.sink.Writes() == started && h.sink.interrupts.size() == 2 && h.ledger.Snapshot().oldestRecord == "awaiting worker submit 0x00130000"));

    // Tile 0, then the resumed entry replays tile 1 and submits the deferred segments.
    worker.Run([&]
               {
                   h.ledger.MarkReplayThread();
               });
    std::uint32_t wptr = 0x20;
    for (int tile = 0; tile < 2; ++tile)
        for (const auto [segment, dwords] : { std::pair{ kTile0, 0x10U }, std::pair{ kTile1, 0x20U } })
        {
            worker.Submit(h.ledger, segment, dwords, wptr);
            wptr += 3;
        }
    h.ledger.Pump();
    UNSCOPED_INFO("replays write only RPTR, through the last replay");
    REQUIRE((h.sink.Writes().size() == started.size() + 1 && h.sink.Writes().back() == Write{ kWriteback, 0x29 }));
    worker.Submit(h.ledger, kEndFence, 0x8, 0x30);
    worker.Submit(h.ledger, kNextFrame, 0x20, 0x33);
    while (h.ledger.Pump())
    {
    }
    auto expected = started;
    expected.insert(expected.end(),
                    {
                        { kWriteback, 0x29 },
                        { kBlock + kCursorOffset, 0x40 },
                        { kBlock, 9 },
                        { kWriteback, 0x30 },
                        { kBlock + kCursorOffset, 0x80 },
                        { kBlock, 10 },
                        { kWriteback, 0x33 },
                    });
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("the deferred fences release after their worker submits, in order, with RPTR increasing");
    REQUIRE((h.sink.Writes() == expected && snapshot.replaySubmits == 4 && snapshot.deferredSpans == 2 && snapshot.callbacksReleased == 2 &&
             h.failures.empty()));
}

// MRT prepass backlog preserves two tiled lists across worker replay.
void testTiledListBacklog()
{
    constexpr std::uint32_t kMrtSegment = 0x1EBB00C0, kMrtDwords = 4063;
    constexpr std::uint32_t kMrtFence = 0x1EBFD360; // EndTiling's 10-dword fence buffer
    constexpr std::uint32_t kMrtSide = 0x00170000, kMrtCoher = 0x00180000;
    constexpr std::uint32_t kMainSegment = 0x00190000, kMainSide = 0x001A0000, kMainCoher = 0x001B0000, kMainFence = 0x001C0000;

    Harness h;
    Worker  worker;
    h.sink.handler       = clearCpuBit;
    const auto endTiling = [&](std::uint32_t side, std::uint32_t fenceBuffer, std::uint32_t fence)
    {
        h.ledger.Barrier(0x8269BC54);
        h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, side);
        h.ledger.Fence(kBlock, fence, fence << 4, fenceBuffer);
    };

    // The MRT list ends while the worker is idle: COHER and the callback buffer are kicked directly.
    h.ledger.BeginTiledList();
    h.ledger.TiledSegment(kMrtSegment, kMrtDwords);
    h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
    endTiling(kMrtSide, kMrtFence, 9);
    h.ledger.DirectSubmit(kMrtCoher, 0x10);
    h.ledger.Kick(0x10);
    h.ledger.DirectSubmit(kMrtSide, 0x20);
    h.ledger.Kick(0x18);
    h.ledger.Defer(kMrtFence, 10);
    // The main list ends while the worker is busy: all three buffers are deferred.
    h.ledger.BeginTiledList();
    h.ledger.TiledSegment(kMainSegment, 0x20);
    h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
    endTiling(kMainSide, kMainFence, 10);
    h.ledger.Defer(kMainCoher, 0x10);
    h.ledger.Defer(kMainSide, 0x20);
    h.ledger.Defer(kMainFence, 10);
    // The next frame's list begins before the worker replays the MRT list.
    h.ledger.BeginTiledList();
    h.ledger.TiledSegment(0x001D0000, 0x30);
    while (h.ledger.Pump())
    {
    }
    UNSCOPED_INFO("the MRT callbacks start the worker; the MRT fence waits for it");
    REQUIRE((h.sink.interrupts.size() == 2 && h.ledger.Snapshot().oldestRecord == "awaiting worker submit 0x1ebfd360"));

    worker.Run([&]
               {
                   h.ledger.MarkReplayThread();
               });
    std::uint32_t wptr = 0x20;
    for (int tile = 0; tile < 3; ++tile, wptr += 3)
        worker.Submit(h.ledger, kMrtSegment, kMrtDwords, wptr);
    UNSCOPED_INFO("the worker replays the MRT list behind two newer lists: " + failureDetail(h.failures));
    REQUIRE(h.failures.empty());
    for (const auto [buffer, dwords] : { std::pair{ kMrtFence, 10U }, std::pair{ kMainCoher, 0x10U }, std::pair{ kMainSide, 0x20U } })
    {
        worker.Submit(h.ledger, buffer, dwords, wptr);
        wptr += 3;
    }
    while (h.ledger.Pump())
    {
    }
    UNSCOPED_INFO("the main list's callback buffer, chained after the MRT fence, starts it: " + failureDetail(h.failures));
    REQUIRE((h.sink.interrupts.size() == 4 && h.ledger.Snapshot().oldestRecord == "awaiting worker submit 0x001c0000" && h.failures.empty()));
    for (int tile = 0; tile < 2; ++tile, wptr += 3)
        worker.Submit(h.ledger, kMainSegment, 0x20, wptr);
    worker.Submit(h.ledger, kMainFence, 10, wptr);
    while (h.ledger.Pump())
    {
    }
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("both lists replay and every fence releases in order: " + failureDetail(h.failures));
    REQUIRE((h.failures.empty() && snapshot.replaySubmits == 5 && snapshot.deferredSpans == 4 && snapshot.tiledListsStarted == 2 &&
             snapshot.maxTiledLists == 3 && snapshot.lastReleasedFence == 10 && readPointers(h.sink).back() == wptr));
}

} // namespace

// Suspended swap re-presents after 30 ms; bracket is device-owned.
void testDeviceOwnerSwap()
{
    constexpr std::uint32_t kFront = 0x1F000000;
    Harness                 h;
    Worker                  worker;
    worker.Run([&]
               {
                   h.ledger.MarkReplayThread();
               });
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Swap(kFront);
    // BlockUntilIdle 0x8269C810 fences and kicks before the flag store.
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    h.ledger.Suspend();
    h.ledger.RequestFence(3, kBlock);
    // The main frame's draw is still on the host while the worker swaps, so
    // nothing the brackets recorded may reach the guest before it completes.
    for (std::uint32_t swap = 0; swap < 3; ++swap)
        worker.Run([&]
                   {
                       h.ledger.BeginDeviceOwnerSwap();
                       h.ledger.ScratchWrite(kFlip, 1, 0x826A419C);
                       h.ledger.GpuWait(kFlip, 1, 0x826A419C);
                       h.ledger.GpuTimestamp(kBlock + kTimestampOffset, kBlock);
                       h.ledger.Swap(kFront);
                       h.ledger.Fence(kBlock, 4 + swap, 0x80 + 0x40 * swap);
                       h.ledger.DirectSubmit(kNextFrame, 0x10);
                       h.ledger.Kick(0x20 + 0x10 * swap);
                       h.ledger.RequestFence(4 + swap, kBlock);
                       UNSCOPED_INFO("the bracket's records wait for the pending host fence");
                       REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty()));
                       h.ledger.EndDeviceOwnerSwap();
                   });
    h.ledger.Resume();
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(2, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Fence(kBlock, 7, 0x140);
    h.ledger.Kick(0x50);
    UNSCOPED_INFO("after resume everything still waits for the main frame's host fence");
    REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty() && h.draws.flushed == std::vector<std::uint64_t>{ 1 }));

    h.draws.completed = 1;
    while (h.ledger.Pump())
    {
    }
    std::vector<Write> expected{ { kBlock + kCursorOffset, 0x40 }, { kBlock, 3 }, { kWriteback, 0x10 } };
    for (std::uint32_t swap = 0; swap < 3; ++swap)
        expected.insert(expected.end(),
                        { { kFlip, 1 }, { kBlock + kTimestampOffset, swap + 1 }, { kBlock + kCursorOffset, 0x80 + 0x40 * swap }, { kBlock, 4 + swap }, { kWriteback, 0x20 + 0x10 * swap } });
    UNSCOPED_INFO("the completed fence releases the main span, then each bracket's scratch, timestamp, fence and RPTR in order");
    REQUIRE(h.sink.Writes() == expected);

    h.draws.completed = 2;
    while (h.ledger.Pump())
    {
    }
    const auto snapshot = h.ledger.Snapshot();
    UNSCOPED_INFO("three deferred swaps between suspend and resume pass: " + snapshot.failure.value_or("none"));
    REQUIRE((h.failures.empty() && snapshot.deviceSuspends == 1 && snapshot.deferredSwaps == 3 && snapshot.swaps == 4));
    UNSCOPED_INFO("the main span after resume releases last");
    REQUIRE((readPointers(h.sink) == std::vector<std::uint32_t>{ 0x10, 0x20, 0x30, 0x40, 0x50 } && snapshot.lastReleasedFence == 7 && !snapshot.pending));
}

// Each departure from the suspend and deferred-swap form fails with its code.
void testDeviceOwnerSwapFailures()
{
    const auto failed = [](Harness& h, const std::string& detail)
    {
        return h.failures.size() == 1 && h.failures[0].detail == detail;
    };
    Worker worker;
    // The worker's bracket body from the flip request through its kick.
    const auto deferredSwap = [](CompletionLedger& ledger)
    {
        ledger.ScratchWrite(kFlip, 1, 0x826A419C);
        ledger.Swap(0x1F000000);
        ledger.Kick(0x20);
    };

    Harness unsuspended(NativeDrawMode::Skip);
    worker.Run([&]
               {
                   unsuspended.ledger.BeginDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a deferred swap without a suspend fails");
    REQUIRE(failed(unsuspended, "deferred_swap_unsuspended"));

    Harness mainRecord(NativeDrawMode::Skip);
    mainRecord.ledger.Suspend();
    mainRecord.ledger.RequestFence(3, kBlock);
    mainRecord.ledger.Fence(kBlock, 3, 0x40);
    UNSCOPED_INFO("a main record while suspended fails; its fence wait does not");
    REQUIRE(failed(mainRecord, "device_suspended_record fence at 0x8269bca8"));

    // Only the bracket's own thread is the device thread while it is open.
    Harness duringBracket(NativeDrawMode::Skip);
    duringBracket.ledger.Suspend();
    worker.Run([&]
               {
                   duringBracket.ledger.BeginDeviceOwnerSwap();
               });
    duringBracket.ledger.Fence(kBlock, 3, 0x40);
    UNSCOPED_INFO("a main record during the worker's bracket fails");
    REQUIRE(failed(duringBracket, "device_suspended_record fence at 0x8269bca8"));

    Harness workerDraw(NativeDrawMode::Skip);
    workerDraw.ledger.Suspend();
    worker.Run([&]
               {
                   workerDraw.ledger.MarkReplayThread();
                   workerDraw.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
               });
    UNSCOPED_INFO("a worker draw outside the bracket fails");
    REQUIRE(failed(workerDraw, "progress_on_replay_thread draw at 0x82303e40"));

    Harness unkicked(NativeDrawMode::Skip);
    unkicked.ledger.Suspend();
    worker.Run([&]
               {
                   unkicked.ledger.BeginDeviceOwnerSwap();
                   unkicked.ledger.ScratchWrite(kFlip, 1, 0x826A419C);
                   unkicked.ledger.Swap(0x1F000000);
                   unkicked.ledger.EndDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a deferred swap that never kicks fails");
    REQUIRE(failed(unkicked, "deferred_swap_unkicked: scratch_write at 0x826a419c"));

    Harness unswapped(NativeDrawMode::Skip);
    unswapped.ledger.Suspend();
    worker.Run([&]
               {
                   unswapped.ledger.BeginDeviceOwnerSwap();
                   unswapped.ledger.ScratchWrite(kFlip, 1, 0x826A419C);
                   unswapped.ledger.Kick(0x20);
                   unswapped.ledger.EndDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a deferred swap without its VdSwap fails");
    REQUIRE(failed(unswapped, "deferred_swap_unswapped"));

    Harness spanOpen(NativeDrawMode::Skip);
    spanOpen.ledger.Fence(kBlock, 3, 0x40);
    spanOpen.ledger.Suspend();
    worker.Run([&]
               {
                   spanOpen.ledger.BeginDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a deferred swap over an unkicked span fails");
    REQUIRE(failed(spanOpen, "deferred_swap_span_open: fence at 0x8269bca8"));

    Harness held(NativeDrawMode::Skip);
    held.ledger.Fence(kBlock, 9, 0x40, kEndFence);
    held.ledger.Suspend();
    worker.Run([&]
               {
                   held.ledger.BeginDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a deferred swap over a held EndTiling buffer fails");
    REQUIRE(failed(held, "deferred_swap_held"));

    Harness epochOpen(NativeDrawMode::Skip);
    epochOpen.ledger.Clear(1);
    epochOpen.ledger.Kick(0x10);
    epochOpen.ledger.Suspend();
    worker.Run([&]
               {
                   epochOpen.ledger.BeginDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a deferred swap would close the main thread's unswapped frame work");
    REQUIRE(failed(epochOpen, "deferred_swap_epoch_open"));

    Harness resumed(NativeDrawMode::Skip);
    resumed.ledger.Suspend();
    worker.Run([&]
               {
                   resumed.ledger.BeginDeviceOwnerSwap();
               });
    resumed.ledger.Resume();
    UNSCOPED_INFO("a resume inside the bracket fails");
    REQUIRE(failed(resumed, "resume_during_deferred_swap"));

    Harness unsuspendedResume(NativeDrawMode::Skip);
    unsuspendedResume.ledger.Resume();
    UNSCOPED_INFO("a resume without a suspend fails");
    REQUIRE(failed(unsuspendedResume, "resume_unsuspended"));

    Harness nestedSuspend(NativeDrawMode::Skip);
    nestedSuspend.ledger.Suspend();
    nestedSuspend.ledger.Suspend();
    UNSCOPED_INFO("a second suspend fails");
    REQUIRE(failed(nestedSuspend, "suspend_nested"));

    Harness nested(NativeDrawMode::Skip);
    nested.ledger.Suspend();
    worker.Run([&]
               {
                   nested.ledger.BeginDeviceOwnerSwap();
                   nested.ledger.BeginDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a bracket inside a bracket fails");
    REQUIRE(failed(nested, "deferred_swap_nested"));

    Harness unopenedEnd(NativeDrawMode::Skip);
    unopenedEnd.ledger.Suspend();
    worker.Run([&]
               {
                   unopenedEnd.ledger.EndDeviceOwnerSwap();
               });
    UNSCOPED_INFO("a bracket end without its begin fails");
    REQUIRE(failed(unopenedEnd, "deferred_swap_unopened"));

    // The worker swap without its bracket is the replay-thread failure the
    // bracket replaces, and the worker is the replay thread again after one.
    Harness unbracketed(NativeDrawMode::Skip);
    unbracketed.ledger.Suspend();
    worker.Run([&]
               {
                   unbracketed.ledger.MarkReplayThread();
                   deferredSwap(unbracketed.ledger);
               });
    UNSCOPED_INFO("a worker swap without its bracket fails");
    REQUIRE(failed(unbracketed, "progress_on_replay_thread scratch_write at 0x826a419c"));
    Harness after(NativeDrawMode::Skip);
    after.ledger.Suspend();
    worker.Run([&]
               {
                   after.ledger.MarkReplayThread();
                   after.ledger.BeginDeviceOwnerSwap();
                   deferredSwap(after.ledger);
                   after.ledger.EndDeviceOwnerSwap();
                   after.ledger.Fence(kBlock, 3, 0x40);
               });
    UNSCOPED_INFO("a worker record after the bracket fails");
    REQUIRE(failed(after, "progress_on_replay_thread fence at 0x8269bca8"));
}

// Device release/acquire joins loading and main records and restores ordering.
void testDeviceHandoff()
{
    // Handoff follows 0x8268CF50 release/0x8268CF10 acquire.
    Harness h;
    Worker  loader;
    h.ledger.AcquireDevice();
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.ReleaseDevice();
    loader.Run([&]
               {
                   h.ledger.AcquireDevice();
                   h.ledger.Fence(kBlock, 4, 0x80);
                   h.ledger.Kick(0x10);
                   h.ledger.Fence(kBlock, 5, 0xC0);
                   h.ledger.ReleaseDevice();
               });
    h.ledger.AcquireDevice();
    h.ledger.Fence(kBlock, 6, 0x100);
    h.ledger.Kick(0x20);
    h.ledger.ReleaseDevice();
    UNSCOPED_INFO("each acquire takes over the open span the previous owner released");
    REQUIRE((h.failures.empty() && h.ledger.Snapshot().deviceHandoffs == 2));
    while (h.ledger.Pump())
        ;
    UNSCOPED_INFO("both threads' records release in program order");
    REQUIRE(h.sink.Writes() == std::vector<Write>{ { kBlock + kCursorOffset, 0x40 },
                                                   { kBlock, 3 },
                                                   { kBlock + kCursorOffset, 0x80 },
                                                   { kBlock, 4 },
                                                   { kWriteback, 0x10 },
                                                   { kBlock + kCursorOffset, 0xC0 },
                                                   { kBlock, 5 },
                                                   { kBlock + kCursorOffset, 0x100 },
                                                   { kBlock, 6 },
                                                   { kWriteback, 0x20 } });

    // The main thread kept the device: the loader's acquire is unordered.
    Harness stolen;
    Worker  thief;
    stolen.ledger.AcquireDevice();
    stolen.ledger.Fence(kBlock, 3, 0x40);
    thief.Run([&]
              {
                  stolen.ledger.AcquireDevice();
              });
    UNSCOPED_INFO("an acquire while another thread owns the device fails the session");
    REQUIRE((stolen.failures.size() == 1 && stolen.failures[0].detail == "device_acquired_while_owned"));

    // A record from a thread that never acquired the released device.
    Harness unacquired;
    Worker  stray;
    unacquired.ledger.AcquireDevice();
    unacquired.ledger.Fence(kBlock, 3, 0x40);
    unacquired.ledger.ReleaseDevice();
    stray.Run([&]
              {
                  unacquired.ledger.Fence(kBlock, 4, 0x80);
              });
    UNSCOPED_INFO("a record without an acquire still fails as a second thread");
    REQUIRE((unacquired.failures.size() == 1 && unacquired.failures[0].detail == "second_submit_thread"));

    // Only the owner's release frees the device.
    Harness foreign;
    Worker  other;
    foreign.ledger.AcquireDevice();
    other.Run([&]
              {
                  foreign.ledger.ReleaseDevice();
                  foreign.ledger.AcquireDevice();
              });
    UNSCOPED_INFO("another thread's release leaves the owner, so its acquire still fails");
    REQUIRE((foreign.failures.size() == 1 && foreign.failures[0].detail == "device_acquired_while_owned"));
}

// Everything a scripted run exposes: the debt view after the spans release,
// guest writes, host flushes, failures and census forms.
std::string observe(Harness& h)
{
    h.draws.completed = 100;
    for (int i = 0; i < 4; ++i)
        h.ledger.Pump();
    const auto  s   = h.ledger.Snapshot();
    std::string out = std::format("released {} partial {} dropped {} pending {} oldest {} closed {} wp {:#x} unowned [{}] record [{}] failure [{}] target {} completed {} emitter {:#x}\nskipped",
                                  s.spansReleased,
                                  s.partialSpans,
                                  s.spansDropped,
                                  s.pending,
                                  s.oldestSpan,
                                  s.oldestClosed,
                                  s.writePointer,
                                  s.unowned,
                                  s.oldestRecord,
                                  s.failure.value_or("none"),
                                  s.hostTarget,
                                  s.hostCompleted,
                                  s.unmodeledEmitter);
    for (const auto count : s.skipped)
        out += std::format(" {}", count);
    out += '\n';
    for (const auto& [address, value] : h.sink.Writes())
        out += std::format("write {:#x} {:#x}\n", address, value);
    for (const auto sequence : h.draws.flushed)
        out += std::format("flush {}\n", sequence);
    for (const auto mark : h.draws.skipped)
        out += std::format("image skipped {}\n", mark);
    for (const auto mark : h.draws.written)
        out += std::format("image written {}\n", mark);
    for (const auto mark : h.draws.discarded)
        out += std::format("image discarded {}\n", mark);
    const auto form = [&](const char* label, const LedgerFailure& failure)
    {
        out += std::format("{} {} {} {:#x}\n", label, failure.detail, ProgressKindName(failure.kind), failure.address);
    };
    for (const auto& failure : h.failures)
        form("failure", failure);
    for (const auto& failure : h.censused)
        form("reported", failure);
    for (const auto& counted : h.ledger.Census())
        form(std::format("form x{}", counted.count).c_str(), counted.failure);
    return out;
}

struct DrawScenario
{
    const char*                          name;
    std::function<std::string(Harness&)> run;           // returns notes for the transcript
    const char*                          strictFailure; // text the strict transcript must hold; empty for none
};

// The open-draw slot option changes only where a thread's open draw is kept:
// each script must give identical results with it off and on, in every mode.
void testReservedDrawSlot()
{
    using Hook          = NativeDrawHook;
    constexpr auto none = std::nullopt;
    const auto     done = [](Harness& h)
    {
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Kick(0x10);
    };

    const std::vector<DrawScenario> scenarios{
        { "one thread",
          [&](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              h.ledger.BeginDraw(Hook::NonindexedUp, kCaller);
              h.ledger.FinishDraw(2, Hook::NonindexedUp, kCaller, NativeDrawReason::NoNativeRoute, "family fixture");
              for (std::uint64_t sequence = 3; sequence < 40; ++sequence)
              {
                  h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
                  h.ledger.FinishDraw(sequence, Hook::IndexedUp, kCaller, none);
              }
              done(h);
              return std::string();
          },
          "no_native_route" },
        { "detach and finish on another thread",
          [&](Harness& h)
          {
              Worker decider;
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              const auto draw  = h.ledger.DetachDraw();
              const auto again = h.ledger.DetachDraw();
              h.ledger.Kick(0x10);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(2, Hook::IndexedUp, kCaller, none);
              if (draw)
              {
                  decider.Run([&]
                              {
                                  h.ledger.FinishDraw(*draw, 1, Hook::IndexedUp, kCaller, none);
                              });
                  h.ledger.FinishDraw(*draw, 1, Hook::IndexedUp, kCaller, none);
              }
              // The detached slot is free again for this thread's next draw.
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(3, Hook::IndexedUp, kCaller, none);
              return std::format("detached {} again {}", draw.has_value(), again.has_value());
          },
          "" },
        { "begin without finish, then begin",
          [&](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(2, Hook::IndexedUp, kCaller, none);
              done(h);
              return std::string();
          },
          "draw_abandoned" },
        { "finish without begin",
          [&](Harness& h)
          {
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(2, Hook::IndexedUp, kCaller, none);
              h.ledger.FinishDraw(3, Hook::NonindexedUp, kCaller, NativeDrawReason::NoNativeRoute);
              done(h);
              return std::string();
          },
          "no_native_route" },
        { "mismatched hook or caller at finish",
          [&](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(1, Hook::NonindexedUp, kCaller, none);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(2, Hook::IndexedUp, kCaller + 4, none);
              done(h);
              return std::string();
          },
          "draw_abandoned" },
        { "two threads with interleaved open draws",
          [&](Harness& h)
          {
              Worker     other;
              const auto handOff = [&](Hook hook)
              {
                  h.ledger.AcquireDevice();
                  h.ledger.BeginDraw(hook, kCaller);
                  h.ledger.ReleaseDevice();
              };
              handOff(Hook::IndexedUp);
              other.Run([&]
                        {
                            h.ledger.AcquireDevice();
                            h.ledger.BeginDraw(Hook::NonindexedUp, kCaller);
                            h.ledger.ReleaseDevice();
                        });
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              other.Run([&]
                        {
                            h.ledger.FinishDraw(2, Hook::NonindexedUp, kCaller, none);
                        });
              // Both slots again, finished in the opposite order.
              handOff(Hook::IndexedUp);
              other.Run([&]
                        {
                            h.ledger.AcquireDevice();
                            h.ledger.BeginDraw(Hook::NonindexedUp, kCaller);
                            h.ledger.ReleaseDevice();
                        });
              other.Run([&]
                        {
                            h.ledger.FinishDraw(4, Hook::NonindexedUp, kCaller, none);
                        });
              h.ledger.FinishDraw(3, Hook::IndexedUp, kCaller, none);
              h.ledger.AcquireDevice();
              done(h);
              h.ledger.ReleaseDevice();
              return std::string();
          },
          "" },
        { "abandoned detached draw",
          [&](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              const auto draw = h.ledger.DetachDraw();
              if (draw)
              {
                  h.ledger.AbandonDraw(*draw);
                  h.ledger.AbandonDraw(*draw);
              }
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              done(h);
              return std::format("detached {}", draw.has_value());
          },
          "draw_abandoned" },
        { "draw between an open resolve and its copy",
          [&](Harness& h)
          {
              h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishResolve(2, false, false);
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
              h.ledger.FinishResolve(3, false, false);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
              h.ledger.FinishDraw(4, Hook::IndexedUp, kCaller, none);
              h.ledger.FinishResolve(5, false, false);
              done(h);
              return std::string();
          },
          "resolve_copy_not_captured" },
        { "ring epoch reset with an open draw",
          [&](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.BeginRingEpoch();
              h.ledger.RegisterWriteback(kWriteback);
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(2, Hook::IndexedUp, kCaller, none);
              done(h);
              return std::string();
          },
          "" },
        { "failed ledger",
          [&](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.Fail("fixture_fatal", ProgressKind::Draw, 0, true);
              const auto draw = h.ledger.DetachDraw();
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              if (draw)
                  h.ledger.FinishDraw(*draw, 2, Hook::IndexedUp, kCaller, none);
              done(h);
              return std::format("detached {}", draw.has_value());
          },
          "fixture_fatal" },
        { "closed ledger",
          [&](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.Close();
              const auto draw = h.ledger.DetachDraw();
              h.ledger.FinishDraw(1, Hook::IndexedUp, kCaller, none);
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              if (draw)
                  h.ledger.FinishDraw(*draw, 2, Hook::IndexedUp, kCaller, none);
              h.ledger.AbandonDraw(draw.value_or(CompletionLedger::DetachedDraw{}));
              done(h);
              return std::format("detached {}", draw.has_value());
          },
          "" },
    };

    const NativeDrawMode modes[] = { NativeDrawMode::Strict, NativeDrawMode::Skip, NativeDrawMode::Census };
    for (const auto mode : modes)
    {
        for (const auto& scenario : scenarios)
        {
            const auto run = [&](bool reserved)
            {
                Harness     h(mode, true, reserved);
                std::string notes = scenario.run(h);
                return notes + "\n" + observe(h);
            };
            const auto legacy   = run(false);
            const auto reserved = run(true);
            UNSCOPED_INFO(std::format("{} in mode {}\n{}--- reserved\n{}", scenario.name, static_cast<int>(mode), legacy, reserved));
            REQUIRE(legacy == reserved);
            if (mode == NativeDrawMode::Strict && *scenario.strictFailure)
            {
                UNSCOPED_INFO(std::format("{} exercises {}", scenario.name, scenario.strictFailure));
                REQUIRE(legacy.find(scenario.strictFailure) != std::string::npos);
            }
        }
    }
}

// BeginDetachedDraw is BeginDraw then DetachDraw: each script runs with either
// form, in every mode and with the open-draw slot option off and on, and must
// expose the same detached record, ledger state, writes and failures.
void testBeginDetachedDraw()
{
    using Hook          = NativeDrawHook;
    using Begin         = std::function<std::optional<CompletionLedger::DetachedDraw>(Harness&)>;
    constexpr auto none = std::nullopt;

    struct Scenario
    {
        const char*                                        name;
        std::function<std::string(Harness&, const Begin&)> run;
        const char*                                        strictFailure;
    };

    const auto describe = [](const std::optional<CompletionLedger::DetachedDraw>& draw)
    {
        return draw ? std::format("detached span {} index {}", draw->span, draw->index) : std::string("detached none");
    };
    const auto done = [](Harness& h)
    {
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Kick(0x10);
    };

    const std::vector<Scenario> scenarios{
        { "settled on another thread",
          [&](Harness& h, const Begin& begin)
          {
              Worker     decider;
              const auto draw = begin(h);
              h.ledger.Kick(0x10);
              if (draw)
                  decider.Run([&]
                              {
                                  h.ledger.FinishDraw(*draw, 1, Hook::IndexedUp, kCaller, none);
                              });
              // The thread's slot is free for its next draw.
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.FinishDraw(2, Hook::IndexedUp, kCaller, none);
              return describe(draw) + " again " + describe(h.ledger.DetachDraw());
          },
          "" },
        { "refused verdict",
          [&](Harness& h, const Begin& begin)
          {
              const auto draw = begin(h);
              if (draw)
                  h.ledger.FinishDraw(*draw, 1, Hook::IndexedUp, kCaller, NativeDrawReason::NoNativeRoute, "family fixture");
              done(h);
              return describe(draw);
          },
          "no_native_route" },
        { "mismatched finish",
          [&](Harness& h, const Begin& begin)
          {
              const auto draw = begin(h);
              if (draw)
                  h.ledger.FinishDraw(*draw, 1, Hook::NonindexedUp, kCaller, none);
              done(h);
              return describe(draw);
          },
          "draw_abandoned" },
        { "abandoned",
          [&](Harness& h, const Begin& begin)
          {
              const auto draw = begin(h);
              if (draw)
                  h.ledger.AbandonDraw(*draw);
              done(h);
              return describe(draw);
          },
          "draw_abandoned" },
        { "stale open draw",
          [&](Harness& h, const Begin& begin)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              const auto draw = begin(h);
              if (draw)
                  h.ledger.FinishDraw(*draw, 1, Hook::IndexedUp, kCaller, none);
              done(h);
              return describe(draw);
          },
          "draw_abandoned" },
        { "open resolve",
          [&](Harness& h, const Begin& begin)
          {
              h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
              const auto draw = begin(h);
              h.ledger.FinishResolve(2, false, false);
              if (draw)
                  h.ledger.FinishDraw(*draw, 1, Hook::IndexedUp, kCaller, none);
              done(h);
              return describe(draw);
          },
          "resolve_copy_not_captured" },
        { "failed ledger after a draw was left open",
          [&](Harness& h, const Begin& begin)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.Fail("fixture_fatal", ProgressKind::Draw, 0, true);
              const auto draw = begin(h);
              if (draw)
                  h.ledger.FinishDraw(*draw, 2, Hook::IndexedUp, kCaller, none);
              done(h);
              return describe(draw);
          },
          "fixture_fatal" },
        { "failed ledger, nothing open",
          [&](Harness& h, const Begin& begin)
          {
              h.ledger.Fail("fixture_fatal", ProgressKind::Draw, 0, true);
              const auto draw = begin(h);
              done(h);
              return describe(draw);
          },
          "fixture_fatal" },
        { "closed ledger after a draw was left open",
          [&](Harness& h, const Begin& begin)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              h.ledger.Close();
              const auto draw = begin(h);
              if (draw)
                  h.ledger.FinishDraw(*draw, 2, Hook::IndexedUp, kCaller, none);
              return describe(draw);
          },
          "" },
        { "closed ledger, nothing open",
          [&](Harness& h, const Begin& begin)
          {
              h.ledger.Close();
              return describe(begin(h));
          },
          "" },
    };

    const NativeDrawMode modes[] = { NativeDrawMode::Strict, NativeDrawMode::Skip, NativeDrawMode::Census };
    for (const auto mode : modes)
    {
        for (const auto reserved : { false, true })
        {
            for (const auto& scenario : scenarios)
            {
                const auto run = [&](bool combined)
                {
                    Harness     h(mode, true, reserved);
                    const Begin begin = [&](Harness& target) -> std::optional<CompletionLedger::DetachedDraw>
                    {
                        if (combined)
                            return target.ledger.BeginDetachedDraw(Hook::IndexedUp, kCaller);
                        target.ledger.BeginDraw(Hook::IndexedUp, kCaller);
                        return target.ledger.DetachDraw();
                    };
                    const auto notes = scenario.run(h, begin);
                    return std::format("{}\nwakes {}\n{}", notes, h.wakes, observe(h));
                };
                const auto twoCalls = run(false);
                const auto combined = run(true);
                UNSCOPED_INFO(std::format("{} in mode {} reserved {}\n{}--- combined\n{}", scenario.name, static_cast<int>(mode), reserved, twoCalls, combined));
                REQUIRE(twoCalls == combined);
                if (mode == NativeDrawMode::Strict && *scenario.strictFailure)
                {
                    UNSCOPED_INFO(std::format("{} exercises {}", scenario.name, scenario.strictFailure));
                    REQUIRE(twoCalls.find(scenario.strictFailure) != std::string::npos);
                }
            }
        }
    }
}

// A detached record put back is the thread's open draw again, as if never detached.
void testReopenDraw()
{
    Harness    reopened;
    const auto draw = reopened.ledger.BeginDetachedDraw(NativeDrawHook::IndexedUp, kCaller);
    REQUIRE(draw.has_value());
    reopened.ledger.ReopenDraw(*draw);
    reopened.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    UNSCOPED_INFO("the reopened draw settles through the plain finish and leaves no open draw");
    REQUIRE((!reopened.ledger.DetachDraw().has_value() && reopened.failures.empty()));

    Harness    settled;
    const auto done = settled.ledger.BeginDetachedDraw(NativeDrawHook::IndexedUp, kCaller);
    REQUIRE(done.has_value());
    settled.ledger.FinishDraw(*done, 1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    settled.ledger.ReopenDraw(*done);
    UNSCOPED_INFO("a settled record is not reopened");
    REQUIRE(!settled.ledger.DetachDraw().has_value());
}

// Wakes the completion thread asked for while `body` ran, on `worker` or here.
int wakesDuring(Harness& h, Worker* worker, const std::function<void()>& body)
{
    const int before = h.wakes;
    if (worker)
        worker->Run(body);
    else
        body();
    return h.wakes - before;
}

struct WakeScenario
{
    const char*                                                      name;
    NativeDrawMode                                                   mode;
    std::function<std::string(Harness&, Worker&, std::vector<int>&)> run; // pushes the wakes of each step
    std::vector<int>                                                 legacyWakes;
    std::vector<int>                                                 reservedWakes;
    std::vector<const char*>                                         holds; // text the transcript must hold
};

// With the slot option, a detached finish or abandon wakes the completion
// thread only when Pump could act: a kicked or sealed span with nothing
// pending, or a raised failure. Transcripts must not change, so every span
// still releases through the kick's own wake or the next pump.
void testReservedDetachedWake()
{
    using Hook          = NativeDrawHook;
    constexpr auto none = std::nullopt;
    const auto     seal = [&](Harness& h, std::vector<int>& wakes)
    {
        h.ledger.Fence(kBlock, 3, 0x40);
        wakes.push_back(wakesDuring(h, nullptr, [&]
                                    {
                                        h.ledger.Kick(0x10);
                                    }));
    };
    const auto detach = [&](Harness& h)
    {
        h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
        const auto draw = h.ledger.DetachDraw();
        REQUIRE(draw.has_value());
        return draw.value_or(CompletionLedger::DetachedDraw{});
    };
    const auto finish = [&](Harness& h, Worker& w, std::vector<int>& wakes, const CompletionLedger::DetachedDraw& draw, std::uint64_t sequence, std::optional<NativeDrawReason> verdict = std::nullopt, Hook hook = Hook::IndexedUp)
    {
        wakes.push_back(wakesDuring(h, &w, [&]
                                    {
                                        h.ledger.FinishDraw(draw, sequence, hook, kCaller, verdict);
                                    }));
    };
    const auto abandon = [&](Harness& h, Worker& w, std::vector<int>& wakes, const CompletionLedger::DetachedDraw& draw)
    {
        wakes.push_back(wakesDuring(h, &w, [&]
                                    {
                                        h.ledger.AbandonDraw(draw);
                                    }));
    };
    const char* const released = "released 1 partial 0";

    const std::vector<WakeScenario> scenarios{
        { "finish in an unkicked span",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              finish(h, w, wakes, draw, 1);
              seal(h, wakes);
              return std::string();
          },
          { 1, 1 },
          { 0, 1 },
          { released } },
        { "finish that completes a kicked span",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              seal(h, wakes);
              finish(h, w, wakes, draw, 1);
              return std::string();
          },
          { 1, 1 },
          { 1, 1 },
          { released } },
        { "finish that completes a sealed span",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              h.ledger.DirectSubmit(kSideBuffer, 0x20);
              wakes.push_back(wakesDuring(h, nullptr, [&]
                                          {
                                              h.ledger.SilentSubmit();
                                          }));
              finish(h, w, wakes, draw, 1);
              return std::string();
          },
          { 1, 1 },
          { 1, 1 },
          { released } },
        { "two detached draws in a kicked span",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto first  = detach(h);
              const auto second = detach(h);
              seal(h, wakes);
              finish(h, w, wakes, first, 1);
              finish(h, w, wakes, second, 2);
              return std::string();
          },
          { 1, 1, 1 },
          { 1, 0, 1 },
          { released } },
        { "finish that raises a failure in an unkicked span",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              finish(h, w, wakes, draw, 1, NativeDrawReason::NoNativeRoute);
              return std::string();
          },
          { 1 },
          { 1 },
          { "no_native_route", "released 0 partial 0" } },
        { "finish after a failure: the earlier span releases, the failing one clears",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto early = detach(h);
              h.ledger.Fence(kBlock, 3, 0x40);
              h.ledger.Kick(0x10);
              const auto late = detach(h);
              h.ledger.Fail("fixture_fatal", ProgressKind::Draw, 0, true);
              finish(h, w, wakes, early, 1);
              finish(h, w, wakes, late, 2);
              return std::string();
          },
          { 1, 0 },
          { 1, 0 },
          { "fixture_fatal", released } },
        { "finish in a closing ledger, span kicked",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              seal(h, wakes);
              h.ledger.BeginClose();
              finish(h, w, wakes, draw, 1, NativeDrawReason::NoNativeRoute);
              return std::string();
          },
          { 1, 1 },
          { 1, 1 },
          { "released 0 partial 0" } },
        { "finish in a closing ledger, span unkicked",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              h.ledger.BeginClose();
              finish(h, w, wakes, draw, 1, NativeDrawReason::NoNativeRoute);
              return std::string();
          },
          { 1 },
          { 0 },
          { "released 0 partial 0" } },
        { "finish and abandon in a closed ledger",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              h.ledger.Close();
              finish(h, w, wakes, draw, 1);
              abandon(h, w, wakes, draw);
              return std::string();
          },
          { 0, 0 },
          { 0, 0 },
          { "released 0 partial 0" } },
        { "skip mode finish with a skippable refusal in an unkicked span",
          NativeDrawMode::Skip,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              finish(h, w, wakes, draw, 1, NativeDrawReason::NoNativeRoute);
              seal(h, wakes);
              return std::string();
          },
          { 1, 1 },
          { 0, 1 },
          { "released 1 partial 1" } },
        { "census mode finish with a mismatched hook in an unkicked span",
          NativeDrawMode::Census,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              finish(h, w, wakes, draw, 1, none, Hook::NonindexedUp);
              seal(h, wakes);
              return std::string();
          },
          { 1, 1 },
          { 0, 1 },
          { "reported draw_abandoned", "released 1 partial 1" } },
        { "finish in a later span while the front span is ready to release",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              h.sink.Set(kFlip, 1);
              h.ledger.GpuWait(kFlip, 0, 0x826A42BC);
              seal(h, wakes);
              const auto draw = detach(h);
              REQUIRE(!h.ledger.Pump());
              // The guest clears the word the front span polls; only the wake tells the pump.
              h.sink.Set(kFlip, 0);
              finish(h, w, wakes, draw, 1);
              const bool pumped = wakes.back() > 0 && h.ledger.Pump();
              return std::format("pump after the wake released {}", pumped);
          },
          { 1, 1 },
          { 1, 1 },
          { "pump after the wake released true", released } },
        { "abandon in an unkicked span, strict",
          NativeDrawMode::Strict,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              abandon(h, w, wakes, draw);
              return std::string();
          },
          { 1 },
          { 1 },
          { "draw_abandoned" } },
        { "abandon in an unkicked span, skip",
          NativeDrawMode::Skip,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              abandon(h, w, wakes, draw);
              seal(h, wakes);
              return std::string();
          },
          { 1, 1 },
          { 0, 1 },
          { "released 0 partial 0" } },
        { "abandon in an unkicked span, census, twice",
          NativeDrawMode::Census,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              abandon(h, w, wakes, draw);
              abandon(h, w, wakes, draw);
              seal(h, wakes);
              return std::string();
          },
          { 1, 0, 1 },
          { 0, 0, 1 },
          { "reported draw_abandoned", "released 1 partial 1" } },
        { "abandon in a kicked span, census",
          NativeDrawMode::Census,
          [&](Harness& h, Worker& w, std::vector<int>& wakes)
          {
              const auto draw = detach(h);
              seal(h, wakes);
              abandon(h, w, wakes, draw);
              return std::string();
          },
          { 1, 1 },
          { 1, 1 },
          { "reported draw_abandoned", "released 1 partial 1" } },
    };

    for (const auto& scenario : scenarios)
    {
        std::string      transcripts[2];
        std::vector<int> wakes[2];
        for (const bool reserved : { false, true })
        {
            Harness    h(scenario.mode, true, reserved);
            Worker     worker;
            const auto notes      = scenario.run(h, worker, wakes[reserved]);
            transcripts[reserved] = notes + "\n" + observe(h);
        }
        UNSCOPED_INFO(std::format("{}\n{}--- reserved\n{}", scenario.name, transcripts[0], transcripts[1]));
        UNSCOPED_INFO(std::format("{}: the transcript does not depend on the option", scenario.name));
        REQUIRE(transcripts[0] == transcripts[1]);
        UNSCOPED_INFO(std::format("{}: wakes with the option off", scenario.name));
        REQUIRE(wakes[0] == scenario.legacyWakes);
        UNSCOPED_INFO(std::format("{}: wakes with the option on", scenario.name));
        REQUIRE(wakes[1] == scenario.reservedWakes);
        for (const auto* text : scenario.holds)
        {
            UNSCOPED_INFO(std::format("{} exercises {}", scenario.name, text));
            REQUIRE(transcripts[0].find(text) != std::string::npos);
        }
    }
}

// ---- Draw runs: one pending record for a run of detached draws ----

constexpr std::uint32_t kRunDestination = 0x1E3B0000;

// Every ledger event the file tests that can fall between two draws of one
// thread, and whether it must stop a run from taking further draws.
enum class Event : std::uint8_t
{
    Fence,
    Kick,
    ResolveRecord,
    ResolveOpen,
    SpanClose,
    Defer,
    Swap,
    Handoff,
    HandoffAway,
    RingReset,
    FailStrict,
    SuspendResume,
    SuspendOnly,
    Invalidate,
    ScratchWrite,
    GpuWait,
    Barrier,
    Timestamp,
    Callback,
    CloseLedger,
    BeginClose,
    RequestFence,
    TiledList,
    PumpNow,
};

struct EventInfo
{
    Event       event;
    const char* name;
    bool        seals;
};

constexpr EventInfo kEvents[] = {
    { Event::Fence, "fence", true },
    { Event::Kick, "kick", true },
    { Event::ResolveRecord, "resolve record", true },
    { Event::ResolveOpen, "open resolve", true },
    { Event::SpanClose, "silent span close", true },
    { Event::Defer, "deferred span close", true },
    { Event::Swap, "swap", true },
    { Event::Handoff, "device handoff and back", true },
    { Event::HandoffAway, "device handoff away", true },
    { Event::RingReset, "ring epoch reset", true },
    { Event::FailStrict, "session failure", true },
    { Event::SuspendResume, "suspend and resume", true },
    { Event::SuspendOnly, "suspend", true },
    { Event::Invalidate, "invalidate state", true },
    { Event::ScratchWrite, "scratch write", true },
    { Event::GpuWait, "gpu wait", true },
    { Event::Barrier, "barrier", true },
    { Event::Timestamp, "gpu timestamp", true },
    { Event::Callback, "callback", true },
    { Event::CloseLedger, "close", true },
    { Event::BeginClose, "begin close", true },
    { Event::RequestFence, "request fence", false },
    { Event::TiledList, "begin tiled list", false },
    { Event::PumpNow, "pump", false },
};

bool needsOtherThread(Event event)
{
    return event == Event::Handoff || event == Event::HandoffAway;
}

void prepareRunHarness(Harness& h)
{
    h.draws.images[500] = rerevved::gpu::guest_d3d::GuestResolveImage{ kRunDestination, { 1, 2, 3, 4 } };
    h.sink.handler      = clearCpuBit;
}

// Applies the event; the note is what it returned, for the transcript.
std::string applyEvent(Harness& h, Worker* other, Event event)
{
    auto& ledger = h.ledger;
    switch (event)
    {
        case Event::Fence:
            ledger.Fence(kBlock, 3, 0x40);
            break;
        case Event::Kick:
            ledger.Kick(0x10);
            break;
        case Event::ResolveRecord:
            ledger.Resolve(kFrontbufferResolveCall, kRunDestination);
            ledger.FinishResolve(500, false, false);
            break;
        case Event::ResolveOpen:
            ledger.Resolve(kFrontbufferResolveCall, kRunDestination);
            break;
        case Event::SpanClose:
            ledger.DirectSubmit(kSideBuffer, 0x20);
            ledger.SilentSubmit();
            break;
        case Event::Defer:
            ledger.Defer(kNextFrame, 0x20);
            break;
        case Event::Swap:
            return std::format("swap partial {}", ledger.Swap(kRunDestination));
        case Event::Handoff:
            other->Run([&]
                       {
                           ledger.AcquireDevice();
                           ledger.ReleaseDevice();
                       });
            ledger.AcquireDevice();
            ledger.ReleaseDevice();
            break;
        case Event::HandoffAway:
            other->Run([&]
                       {
                           ledger.AcquireDevice();
                           ledger.ReleaseDevice();
                       });
            break;
        case Event::RingReset:
            ledger.BeginRingEpoch();
            ledger.RegisterWriteback(kWriteback);
            break;
        case Event::FailStrict:
            ledger.Fail("fixture_fatal", ProgressKind::Draw, 0, true);
            break;
        case Event::SuspendResume:
            ledger.Suspend();
            ledger.Resume();
            break;
        case Event::SuspendOnly:
            ledger.Suspend();
            break;
        case Event::Invalidate:
            ledger.InvalidateState(0x8269BCA8);
            break;
        case Event::ScratchWrite:
            ledger.ScratchWrite(kScratch + 0x20, 7, 0x826A4150);
            break;
        case Event::GpuWait:
            ledger.GpuWait(kFlip, 0, 0x826A42BC);
            break;
        case Event::Barrier:
            ledger.Barrier(0x826A1000);
            break;
        case Event::Timestamp:
            ledger.GpuTimestamp(kBlock + kTimestampOffset, kBlock);
            break;
        case Event::Callback:
            ledger.Callback(kScratch, kCallback, 0x1234, 0x04000002, std::nullopt);
            break;
        case Event::CloseLedger:
            ledger.Close();
            break;
        case Event::BeginClose:
            ledger.BeginClose();
            break;
        case Event::RequestFence:
            ledger.RequestFence(5, kBlock);
            break;
        case Event::TiledList:
            ledger.BeginTiledList();
            break;
        case Event::PumpNow:
            h.draws.completed = 100;
            ledger.Pump();
            break;
    }
    return {};
}

// One draw of a script and the verdict its worker reaches.
struct RunDraw
{
    NativeDrawHook                  hook         = NativeDrawHook::IndexedUp;
    std::uint32_t                   caller       = kCaller;
    std::uint32_t                   settleCaller = kCaller; // the caller its verdict names
    std::uint64_t                   mark         = 0;       // admitted: the operation mark
    std::uint64_t                   sequence     = 0;       // refused: the dispatcher sequence
    std::optional<NativeDrawReason> verdict;
    bool                            abandon = false; // the root unwound with no verdict
    std::string                     refusal;
};

// One draw per character, all of one group sharing a hook and caller:
// a admitted; r refused with a skippable reason; n and d refused with reasons
// a skip session cannot skip; s a skippable refusal whose sequence equals the
// next draw's mark; x unwound; b admitted from another caller, so it cannot
// join the run; m admitted but settled under another caller.
std::vector<RunDraw> makeDraws(std::string_view kinds, std::size_t first, std::size_t group)
{
    std::vector<RunDraw> out;
    for (std::size_t i = 0; i < kinds.size(); ++i)
    {
        const auto n = first + i;
        RunDraw    draw;
        draw.hook     = group % 2 ? NativeDrawHook::NonindexedUp : NativeDrawHook::IndexedUp;
        draw.caller   = kCaller + 0x40 * static_cast<std::uint32_t>(group);
        draw.mark     = 1000 + 10 * n;
        draw.sequence = 100 + n;
        switch (kinds[i])
        {
            case 'r':
                draw.verdict = NativeDrawReason::NoNativeRoute;
                draw.refusal = "family fixture";
                draw.mark    = 0;
                break;
            case 's':
                draw.verdict  = NativeDrawReason::NoNativeRoute;
                draw.sequence = 1000 + 10 * (n + 1);
                draw.mark     = 0;
                break;
            case 'n':
                draw.verdict = NativeDrawReason::NestingMismatch;
                draw.mark    = 0;
                break;
            case 'd':
                draw.verdict = NativeDrawReason::DispatchFailure;
                draw.refusal = "dispatch fixture";
                draw.mark    = 0;
                break;
            case 'x':
                draw.abandon = true;
                draw.mark    = 0;
                break;
            case 'b':
                draw.caller += 0x10;
                break;
            case 'm':
                break;
            default:
                break;
        }
        draw.settleCaller = kinds[i] == 'm' ? draw.caller + 8 : draw.caller;
        out.push_back(std::move(draw));
    }
    return out;
}

// The producer and the worker of a script. With `runs` off every draw is an
// ordinary BeginDraw/DetachDraw record settled with FinishDraw. With it on,
// draws join a run while ExtendDrawRun accepts them: a draw from another caller
// opens a new run, and one refused because an event sealed the run is an
// ordinary record, after which the next draw opens a new run. `producerSeals`
// has the producer end each run it finds closed with SealDrawRun; without it
// the producer never does, and only the events and the worker end a run.
class DrawDriver
{
public:
    DrawDriver(Harness& harness, bool useRuns, bool sealing)
    : h(harness)
    , runs(useRuns)
    , producerSeals(sealing)
    {
    }

    int Extended() const
    {
        return extended;
    }

    int Refused() const
    {
        return refused;
    }

    void Begin(const RunDraw& draw)
    {
        ++begun;
        if (!runs)
        {
            Ordinary(draw);
            return;
        }
        if (current >= 0)
        {
            auto& unit = units[static_cast<std::size_t>(current)];
            if (unit.draws.front().hook == draw.hook && unit.draws.front().caller == draw.caller)
            {
                if (h.ledger.ExtendDrawRun(*unit.run, draw.hook, draw.caller))
                {
                    unit.draws.push_back(draw);
                    h.ledger.PublishDrawRun(*unit.run);
                    ++extended;
                    return;
                }
                ++refused;
                Close();
                Ordinary(draw);
                return;
            }
            Close();
        }
        Unit unit;
        unit.draws = { draw };
        unit.run   = h.ledger.BeginDrawRun(draw.hook, draw.caller);
        if (unit.run)
            h.ledger.PublishDrawRun(*unit.run);
        units.push_back(std::move(unit));
        if (units.back().run)
            current = static_cast<int>(units.size()) - 1;
    }

    void Begin(const std::vector<RunDraw>& draws)
    {
        for (const auto& draw : draws)
            Begin(draw);
    }

    // Settles the next `limit` unsettled draws in begin order (all when
    // negative) from `worker`; the wakes it asked for.
    int Settle(Worker& worker, int limit)
    {
        const int before = h.wakes;
        worker.Run([&]
                   {
                       for (auto& unit : units)
                       {
                           const int left = static_cast<int>(unit.draws.size() - unit.settled);
                           const int take = limit < 0 ? left : std::min(limit, left);
                           if (take == 0)
                               continue;
                           if (limit >= 0)
                               limit -= take;
                           if (unit.run)
                               SettleRun(unit, take);
                           else if (unit.single)
                               SettleOne(unit);
                           unit.settled += static_cast<std::size_t>(take);
                       }
                   });
        return h.wakes - before;
    }

private:
    struct Unit
    {
        std::vector<RunDraw>                          draws;
        std::size_t                                   settled = 0;
        std::optional<CompletionLedger::DetachedDraw> single;
        std::optional<CompletionLedger::DrawRun>      run;
    };

    void Ordinary(const RunDraw& draw)
    {
        h.ledger.BeginDraw(draw.hook, draw.caller);
        Unit unit;
        unit.draws  = { draw };
        unit.single = h.ledger.DetachDraw();
        units.push_back(std::move(unit));
    }

    // The producer finds the current run closed or its caller changed.
    void Close()
    {
        const auto& unit = units[static_cast<std::size_t>(current)];
        if (producerSeals)
            h.ledger.SealDrawRun(*unit.run, unit.draws.size());
        current = -1;
    }

    void SettleOne(const Unit& unit)
    {
        const auto& draw = unit.draws.front();
        if (draw.abandon)
            h.ledger.AbandonDraw(*unit.single);
        else
            h.ledger.FinishDraw(*unit.single, draw.verdict ? draw.sequence : draw.mark, draw.hook, draw.settleCaller, draw.verdict, draw.refusal);
    }

    void SettleRun(const Unit& unit, int take)
    {
        std::vector<CompletionLedger::DrawRunDraw> next;
        for (int i = 0; i < take; ++i)
        {
            const auto& draw = unit.draws[unit.settled + static_cast<std::size_t>(i)];
            next.push_back({ draw.verdict ? draw.sequence : draw.mark, draw.hook, draw.settleCaller, draw.verdict, draw.refusal, draw.abandon });
        }
        h.ledger.SettleDrawRunPrefix(*unit.run, next);
    }

    Harness&          h;
    const bool        runs;
    const bool        producerSeals;
    std::vector<Unit> units;
    int               current  = -1; // the run the producer may still extend
    int               extended = 0, refused = 0, begun = 0;
};

struct RunPattern
{
    const char* before; // draws before the event, one character each
    const char* after;
};

enum class RunSchedule : std::uint8_t
{
    SettleAtEnd,       // every draw settles after the last event
    SettleBeforeEvent, // the first group settles before the event
    SettleAfterEvent,  // ... after it
    PrefixAroundEvent, // two draws settle before the event, one after it
    SettleWhileOpen,   // each first-group draw settles as soon as it begins
};

// A fused run's record text names the verdicts its run still owes; the individual draw's says "its verdict". The
// owed text is checked on its own (testDrawRunWiringOwedReported); everything else must match exactly.
std::string withoutOwedText(std::string text)
{
    constexpr std::string_view kTail = " run draw verdicts";
    constexpr std::string_view kHead = " awaiting ";
    for (auto at = text.find(kTail); at != std::string::npos; at = text.find(kTail))
    {
        const auto head = text.rfind(kHead, at);
        if (head == std::string::npos)
            break;
        text.replace(head, at + kTail.size() - head, " awaiting its verdict");
    }
    return text;
}

struct RunTally
{
    int extended = 0, refused = 0;
};

struct RunTranscript
{
    std::string      text;
    std::vector<int> settleWakes; // the wakes of each settle step
};

// The transcript of one script: the wakes of each step but the settles', which
// are compared as counts apart from it, and the observable state after each
// settlement.
RunTranscript runScript(bool runs, bool producerSeals, NativeDrawMode mode, bool reserved, const EventInfo& event, const RunPattern& pattern, RunSchedule schedule, bool flushRefused, RunTally& tally)
{
    Harness h(mode, true, reserved);
    prepareRunHarness(h);
    h.draws.refuse = flushRefused;
    Worker                  settler;
    std::unique_ptr<Worker> other;
    if (needsOtherThread(event.event))
        other = std::make_unique<Worker>();
    DrawDriver    driver(h, runs, producerSeals);
    RunTranscript out;
    const auto    step = [&](const char* label, const std::function<std::string()>& body)
    {
        const int  before = h.wakes;
        const auto note   = body();
        out.text += std::format("{} {} wakes {}\n", label, note, h.wakes - before);
    };
    const auto settle = [&](int limit, bool observed)
    {
        const auto s = h.ledger.Snapshot();
        out.text += std::format("peek pending {} span {} closed {} unowned [{}] record [{}]\n", s.pending, s.oldestSpan, s.oldestClosed, s.unowned, s.oldestRecord);
        out.settleWakes.push_back(driver.Settle(settler, limit));
        if (observed)
        {
            out.text += observe(h);
            const auto after = h.ledger.Snapshot();
            out.text += std::format("swaps {} partial swaps {}\n", after.swaps, after.partialSwaps);
        }
    };
    const auto first  = makeDraws(pattern.before, 0, 0);
    const auto second = makeDraws(pattern.after, first.size(), 1);
    for (const auto& draw : first)
    {
        driver.Begin(draw);
        if (schedule == RunSchedule::SettleWhileOpen)
            settle(1, false);
    }
    if (schedule == RunSchedule::SettleBeforeEvent)
        settle(-1, true);
    if (schedule == RunSchedule::PrefixAroundEvent)
        settle(2, true);
    step(event.name, [&]
         {
             return applyEvent(h, other.get(), event.event);
         });
    if (schedule == RunSchedule::SettleAfterEvent)
        settle(-1, true);
    if (schedule == RunSchedule::PrefixAroundEvent)
        settle(1, true);
    for (const auto& draw : second)
        driver.Begin(draw);
    step("done", [&]
         {
             h.ledger.Fence(kBlock, 7, 0x80);
             const auto note = std::format("swap partial {}", h.ledger.Swap(kRunDestination));
             h.ledger.Kick(0x20);
             return note;
         });
    settle(-1, true);
    tally.extended += driver.Extended();
    tally.refused += driver.Refused();
    return out;
}

// A script of draws interleaved with each ledger event leaves the same ledger
// state, guest writes, failures, census forms and swap results with draw runs
// as with one detached record per draw, settled whole or by prefixes. The pump
// is woken in the same steps; a run settle wakes it once where individual
// settles wake it once per draw, which nothing observes, since a wake only
// prompts the idempotent pump, so a settle step must wake in both or neither.
void testDrawRunEquivalence()
{
    const RunPattern patterns[] = {
        { "aaa", "aaa" }, // every draw admitted
        { "ara", "aar" }, // a skippable refusal in each group
        { "raa", "xaa" }, // the run's first draw refused, an unwound root
        { "rrr", "rrr" }, // nothing admitted
        { "aan", "aaa" }, // a refusal a skip session cannot skip
        { "a", "" },      // a run of one draw
        { "xa", "ad" },
        { "aba", "aab" }, // another caller ends the run
        { "asa", "aaa" }, // a refusal whose sequence is a later mark
        { "ama", "mmm" }, // verdicts under another caller
    };
    const NativeDrawMode modes[]     = { NativeDrawMode::Strict, NativeDrawMode::Skip, NativeDrawMode::Census };
    const RunSchedule    schedules[] = { RunSchedule::SettleAtEnd, RunSchedule::SettleBeforeEvent, RunSchedule::SettleAfterEvent, RunSchedule::PrefixAroundEvent, RunSchedule::SettleWhileOpen };
    RunTally             tally;
    bool                 flushFailure = false, refusal = false, abandoned = false, census = false, partial = false, swapPartial = false;
    for (const auto mode : modes)
    {
        for (const auto& event : kEvents)
        {
            for (const auto& pattern : patterns)
            {
                for (const auto schedule : schedules)
                {
                    for (const bool flushRefused : { false, true })
                    {
                        if (flushRefused && schedule != RunSchedule::SettleAtEnd)
                            continue;
                        for (const bool reserved : { false, true })
                        {
                            // The slot option also decides whether the producer ends its runs.
                            const auto individual = runScript(false, reserved, mode, reserved, event, pattern, schedule, flushRefused, tally);
                            const auto fused      = runScript(true, reserved, mode, reserved, event, pattern, schedule, flushRefused, tally);
                            bool       wakes      = individual.settleWakes.size() == fused.settleWakes.size();
                            for (std::size_t i = 0; wakes && i < individual.settleWakes.size(); ++i)
                                wakes = (individual.settleWakes[i] > 0) == (fused.settleWakes[i] > 0) && fused.settleWakes[i] <= individual.settleWakes[i];
                            const auto fusedText = withoutOwedText(fused.text);
                            if (individual.text != fusedText || !wakes)
                            {
                                UNSCOPED_INFO(std::format("{} {}|{} mode {} schedule {} reserved {} flush refused {}\n--- individual\n{}--- runs\n{}",
                                                          event.name,
                                                          pattern.before,
                                                          pattern.after,
                                                          static_cast<int>(mode),
                                                          static_cast<int>(schedule),
                                                          reserved,
                                                          flushRefused,
                                                          individual.text,
                                                          fused.text));
                            }
                            REQUIRE(individual.text == fusedText);
                            REQUIRE(wakes);
                            flushFailure |= individual.text.find("draw_flush_failed") != std::string::npos;
                            refusal |= individual.text.find("no_native_route") != std::string::npos;
                            abandoned |= individual.text.find("draw_abandoned") != std::string::npos;
                            census |= individual.text.find("form x") != std::string::npos;
                            partial |= individual.text.find("partial 1") != std::string::npos;
                            swapPartial |= individual.text.find("swap partial true") != std::string::npos;
                        }
                    }
                }
            }
        }
    }
    UNSCOPED_INFO("the scripts exercise a flush failure, refusals, an unwound root, census forms, partial spans and partial swaps");
    REQUIRE((flushFailure && refusal && abandoned && census && partial && swapPartial));
    UNSCOPED_INFO("the run scripts extend runs and meet refusals");
    REQUIRE((tally.extended > 0 && tally.refused > 0));
}

// Each event that orders itself against draw records seals the run, so the
// producer's next draw is a record of its own; the others leave it open.
void testDrawRunSealingEvents()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (const auto& event : kEvents)
    {
        for (const bool reserved : { false, true })
        {
            Harness h(NativeDrawMode::Strict, true, reserved);
            prepareRunHarness(h);
            std::unique_ptr<Worker> other;
            if (needsOtherThread(event.event))
                other = std::make_unique<Worker>();
            const auto run = h.ledger.BeginDrawRun(hook, kCaller);
            REQUIRE(run.has_value());
            h.ledger.PublishDrawRun(*run);
            REQUIRE(h.ledger.ExtendDrawRun(*run, hook, kCaller));
            h.ledger.PublishDrawRun(*run);
            applyEvent(h, other.get(), event.event);
            UNSCOPED_INFO(std::format("{} {} the run", event.name, event.seals ? "seals" : "leaves open"));
            REQUIRE(h.ledger.ExtendDrawRun(*run, hook, kCaller) == !event.seals);
        }
    }
}

CompletionLedger::DrawRunDraw admittedDraw(std::uint64_t mark, NativeDrawHook hook = NativeDrawHook::IndexedUp, std::uint32_t caller = kCaller)
{
    return { mark, hook, caller, std::nullopt, {}, false };
}

void testDrawRunLifecycle()
{
    using Hook = NativeDrawHook;
    for (const bool reserved : { false, true })
    {
        // A run opened and cancelled holds its span until then and leaves no work behind.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE(run.has_value());
            h.ledger.PublishDrawRun(*run);
            h.ledger.Fence(kBlock, 3, 0x40);
            h.ledger.Kick(0x10);
            UNSCOPED_INFO("an unsettled run holds its closed span like an unsettled detached draw");
            REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty()));
            REQUIRE(h.ledger.Snapshot().oldestRecord == "draw indexed_up from 0x82303e40 awaiting 1 of 1 run draw verdicts");
            const int before = h.wakes;
            REQUIRE(h.ledger.CancelDrawRun(*run));
            UNSCOPED_INFO("the cancel that frees a kicked span wakes the pump");
            REQUIRE(h.wakes == before + 1);
            h.draws.completed = 1;
            REQUIRE((h.ledger.Pump() && h.draws.flushed.empty() && h.failures.empty()));
            UNSCOPED_INFO("a cancelled run settles no more");
            REQUIRE((!h.ledger.CancelDrawRun(*run) && !h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller)));
            const CompletionLedger::DrawRunDraw one[] = { admittedDraw(1) };
            REQUIRE(!h.ledger.SettleDrawRunPrefix(*run, one));
        }
        // A run a draw joined is no longer unused.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE((run && h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller)));
            h.ledger.PublishDrawRun(*run);
            UNSCOPED_INFO("a run with a joined draw cannot be cancelled and stays open");
            REQUIRE((!h.ledger.CancelDrawRun(*run) && h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller)));
            h.ledger.PublishDrawRun(*run);
            REQUIRE(h.ledger.SealDrawRun(*run, 3));
        }
        // An event's seal fixes the run's size: the worker settles it with no
        // call from the producer, which may have stopped for good.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            Worker     worker;
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE((run && h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller)));
            h.ledger.PublishDrawRun(*run);
            h.ledger.Kick(0x10);
            const CompletionLedger::DrawRunDraw both[] = { admittedDraw(6), admittedDraw(7) };
            UNSCOPED_INFO("the run holds its span until the worker settles the draws the kick counted");
            REQUIRE(!h.ledger.Pump());
            REQUIRE(h.ledger.Snapshot().oldestRecord == "draw indexed_up from 0x82303e40 awaiting 2 of 2 run draw verdicts");
            bool settled = false;
            worker.Run([&]
                       {
                           settled = h.ledger.SettleDrawRunPrefix(*run, both);
                       });
            REQUIRE(settled);
            h.draws.completed = 7;
            REQUIRE((h.ledger.Pump() && h.draws.flushed == std::vector<std::uint64_t>{ 7 } && h.failures.empty()));
            UNSCOPED_INFO("a settled run settles once, and the producer's own seal still agrees");
            REQUIRE((!h.ledger.SettleDrawRunPrefix(*run, both) && h.ledger.SealDrawRun(*run, 2) == false));
        }
        // The worker settles a run in prefixes while it is open; the hold goes with the seal.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE(run.has_value());
            h.ledger.PublishDrawRun(*run);
            const CompletionLedger::DrawRunDraw first[] = { admittedDraw(3) };
            REQUIRE(h.ledger.SettleDrawRunPrefix(*run, first));
            UNSCOPED_INFO("a fully settled open run holds nothing the debt view shows");
            REQUIRE(h.ledger.Snapshot().oldestRecord == "awaiting CP_RB_WPTR kick");
            REQUIRE((h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller)));
            h.ledger.PublishDrawRun(*run);
            REQUIRE(h.ledger.Snapshot().oldestRecord == "draw indexed_up from 0x82303e40 awaiting 1 of 2 run draw verdicts");
            const CompletionLedger::DrawRunDraw second[] = { admittedDraw(4) };
            REQUIRE(h.ledger.SettleDrawRunPrefix(*run, second));
            UNSCOPED_INFO("the draws settled beyond those joined fail the session");
            REQUIRE(h.ledger.SettleDrawRunPrefix(*run, second) == false);
            REQUIRE((h.failures.size() == 1 && h.failures[0].detail.starts_with("draw_run_overrun")));
        }
        // The producer's count must agree with the draws that joined.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE(run.has_value());
            UNSCOPED_INFO("a seal that miscounts the joined draws fails the session");
            REQUIRE(!h.ledger.SealDrawRun(*run, 5));
            REQUIRE((h.failures.size() == 1 && h.failures[0].detail.starts_with("draw_run_count_mismatch")));
        }
        // A strict refusal in a prefix fails the session at once, so a later draw cannot join.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE((run && h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller)));
            h.ledger.PublishDrawRun(*run);
            const CompletionLedger::DrawRunDraw refused[] = { admittedDraw(3), { 9, Hook::IndexedUp, kCaller, NativeDrawReason::NoNativeRoute, "fixture", false } };
            REQUIRE(h.ledger.SettleDrawRunPrefix(*run, refused));
            UNSCOPED_INFO("the refusal fails the session before the run's other draws settle");
            REQUIRE((h.failures.size() == 1 && h.failures[0].detail.find("no_native_route") != std::string::npos));
            REQUIRE(!h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller));
        }
        // A verdict under another caller is draw_abandoned, as for a detached record, and never releases the fence.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE(run.has_value());
            h.ledger.PublishDrawRun(*run);
            h.ledger.Fence(kBlock, 3, 0x40);
            h.ledger.Kick(0x10);
            const CompletionLedger::DrawRunDraw wrong[] = { admittedDraw(5, Hook::IndexedUp, kCaller + 4) };
            REQUIRE(h.ledger.SettleDrawRunPrefix(*run, wrong));
            h.draws.completed = 5;
            UNSCOPED_INFO("the mismatched verdict fails the span");
            REQUIRE((!h.ledger.Pump() && h.sink.Writes().empty() && h.failures.size() == 1 && h.failures[0].detail.find("draw_abandoned") != std::string::npos));
            UNSCOPED_INFO("only the run's own hook and caller join it");
            REQUIRE((!h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller + 4) && !h.ledger.ExtendDrawRun(*run, Hook::NonindexedUp, kCaller)));
        }
        // Only the producing thread of this ledger extends a run.
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            Harness    elsewhere(NativeDrawMode::Strict, true, reserved);
            Worker     other;
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            REQUIRE(run.has_value());
            h.ledger.PublishDrawRun(*run);
            bool extended = true;
            other.Run([&]
                      {
                          extended = h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller);
                      });
            UNSCOPED_INFO("another thread's draw is its own record, and another ledger's run is not this one's");
            REQUIRE((!extended && !elsewhere.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller) && h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller)));
        }
        // BeginDraw records nothing in a failed or closed session, and neither does a run.
        for (const bool closed : { false, true })
        {
            Harness h(NativeDrawMode::Strict, true, reserved);
            if (closed)
                h.ledger.Close();
            else
                h.ledger.Fail("fixture_fatal", ProgressKind::Draw, 0, true);
            UNSCOPED_INFO((closed ? "closed" : "failed"));
            REQUIRE(!h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller).has_value());
        }
        // A session failure the opening draw itself raises still records it, and no draw joins.
        {
            Harness h(NativeDrawMode::Strict, true, reserved);
            Worker  other;
            other.Run([&]
                      {
                          h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
                      });
            const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
            UNSCOPED_INFO("a draw from a second thread fails the session but is recorded");
            REQUIRE((run.has_value() && !h.ledger.ExtendDrawRun(*run, Hook::IndexedUp, kCaller) && h.failures.size() == 1 && h.failures[0].detail == "second_submit_thread"));
        }
    }
}

// A cancelled unused run leaves the ledger as if it never began: no record, no
// thread ownership, no epoch work, so a suspended owner swap still opens.
void testDrawRunCancelRestores()
{
    using Hook           = NativeDrawHook;
    const auto ownerSwap = [](Harness& h)
    {
        h.ledger.Suspend();
        h.ledger.BeginDeviceOwnerSwap();
        h.ledger.Swap(kRunDestination);
        h.ledger.Kick(0x30);
        h.ledger.EndDeviceOwnerSwap();
        h.ledger.Resume();
    };
    for (const bool reserved : { false, true })
    {
        for (const bool withRecord : { false, true })
        {
            const auto script = [&](bool run)
            {
                Harness h(NativeDrawMode::Strict, true, reserved);
                if (run)
                {
                    const auto opened = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
                    REQUIRE(opened.has_value());
                    h.ledger.PublishDrawRun(*opened);
                    if (withRecord)
                    {
                        // A record after the run, then a kick, leave the run's own record in the middle.
                        h.ledger.Fence(kBlock, 3, 0x40);
                        h.ledger.Kick(0x10);
                    }
                    REQUIRE(h.ledger.CancelDrawRun(*opened));
                }
                else if (withRecord)
                {
                    h.ledger.Fence(kBlock, 3, 0x40);
                    h.ledger.Kick(0x10);
                }
                ownerSwap(h);
                return observe(h);
            };
            const auto never = script(false);
            const auto spent = script(true);
            UNSCOPED_INFO(std::format("reserved {} record {}\n--- never begun\n{}--- cancelled\n{}", reserved, withRecord, never, spent));
            REQUIRE(never == spent);
            REQUIRE(never.find("failure [none]") != std::string::npos);
        }
        // Another thread's first record in the span is not a second submit thread.
        Harness h(NativeDrawMode::Strict, true, reserved);
        Worker  producer;
        producer.Run([&]
                     {
                         const auto run = h.ledger.BeginDrawRun(Hook::IndexedUp, kCaller);
                         h.ledger.PublishDrawRun(*run);
                         h.ledger.CancelDrawRun(*run);
                     });
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Fence(kBlock, 4, 0x44);
        UNSCOPED_INFO("a cancelled run leaves no owner of its span");
        REQUIRE(h.failures.empty());
    }
}

// The ring epoch drops the spans: a run open or sealed but unsettled leaves them
// as dropped individual records would, and nothing settles it afterwards.
void testDrawRunRingEpochReset()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (const bool sealed : { false, true })
    {
        for (const bool reserved : { false, true })
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            const auto run = h.ledger.BeginDrawRun(hook, kCaller);
            REQUIRE((run && h.ledger.ExtendDrawRun(*run, hook, kCaller)));
            h.ledger.PublishDrawRun(*run);
            if (sealed)
                REQUIRE(h.ledger.SealDrawRun(*run, 2));
            h.ledger.BeginRingEpoch();
            h.ledger.RegisterWriteback(kWriteback);
            UNSCOPED_INFO((sealed ? "sealed run" : "open run"));
            REQUIRE((h.ledger.Snapshot().spansDropped == 1 && !h.ledger.Snapshot().pending && !h.ledger.ExtendDrawRun(*run, hook, kCaller)));
            const int                           before = h.wakes;
            const CompletionLedger::DrawRunDraw both[] = { admittedDraw(7), admittedDraw(8) };
            REQUIRE((!h.ledger.SettleDrawRunPrefix(*run, both) && !h.ledger.CancelDrawRun(*run)));
            UNSCOPED_INFO("the dropped run's settle does not wake the pump or count against the new epoch");
            REQUIRE((h.wakes == before && h.failures.empty()));
            // The new epoch's draws are the producer's own records.
            h.ledger.BeginDraw(hook, kCaller);
            h.ledger.FinishDraw(9, hook, kCaller, std::nullopt);
            h.ledger.Fence(kBlock, 3, 0x40);
            h.ledger.Kick(0x10);
            h.draws.completed = 9;
            REQUIRE((h.ledger.Pump() && h.draws.flushed == std::vector<std::uint64_t>{ 9 } && h.failures.empty()));
        }
    }
}

// Wakes of a run settle follow the detached finish rules: with the slot option,
// only a kicked span with nothing pending, or a failure, can let the pump act.
void testDrawRunWakes()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (const bool reserved : { false, true })
    {
        for (const bool kickFirst : { false, true })
        {
            Harness    h(NativeDrawMode::Strict, true, reserved);
            Worker     worker;
            const auto run = h.ledger.BeginDrawRun(hook, kCaller);
            REQUIRE((run && h.ledger.ExtendDrawRun(*run, hook, kCaller)));
            h.ledger.PublishDrawRun(*run);
            REQUIRE(h.ledger.SealDrawRun(*run, 2));
            if (kickFirst)
                h.ledger.Kick(0x10);
            const CompletionLedger::DrawRunDraw both[] = { admittedDraw(2), admittedDraw(3) };
            const int                           woke   = wakesDuring(h, &worker, [&]
                                                                     {
                                             h.ledger.SettleDrawRunPrefix(*run, both);
                                                                     });
            UNSCOPED_INFO(std::format("reserved {} kicked first {}", reserved, kickFirst));
            REQUIRE(woke == (reserved && !kickFirst ? 0 : 1));
            if (!kickFirst)
            {
                const int kicked = wakesDuring(h, nullptr, [&]
                                               {
                                                   h.ledger.Kick(0x10);
                                               });
                REQUIRE(kicked == 1);
            }
            h.draws.completed = 3;
            REQUIRE((h.ledger.Pump() && h.draws.flushed == std::vector<std::uint64_t>{ 3 }));
        }
    }
}

// Extending a run takes no ledger lock: the lock is held, as Pump holds it
// while a guest write starts, and the producer still extends.
void testDrawRunExtendWithoutLock()
{
    constexpr auto                           hook = NativeDrawHook::IndexedUp;
    Harness                                  h;
    Worker                                   producer;
    std::optional<CompletionLedger::DrawRun> run;
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    producer.Run([&]
                 {
                     run = h.ledger.BeginDrawRun(hook, kCaller);
                     h.ledger.PublishDrawRun(*run);
                 });
    REQUIRE(run.has_value());
    bool extended = false, finished = true;
    int  writes     = 0;
    h.draws.writing = [&]
    {
        ++writes;
        finished = producer.RunWithin([&]
                                      {
                                          extended = h.ledger.ExtendDrawRun(*run, hook, kCaller);
                                          h.ledger.PublishDrawRun(*run);
                                      },
                                      std::chrono::seconds(2));
    };
    h.draws.completed = 1;
    REQUIRE(h.ledger.Pump());
    h.draws.writing = nullptr;
    UNSCOPED_INFO("the producer extends and publishes while the ledger lock is held by a pump releasing the earlier span");
    REQUIRE((writes > 0 && finished && extended));
}

// A sealing event on another thread waits for a draw the producer counted but
// has not published, then sees the run's final count.
void testDrawRunPublicationBoundary()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (const bool reserved : { false, true })
    {
        Harness                                  h(NativeDrawMode::Strict, true, reserved);
        Worker                                   producer;
        std::optional<CompletionLedger::DrawRun> run;
        producer.Run([&]
                     {
                         run = h.ledger.BeginDrawRun(hook, kCaller);
                         h.ledger.PublishDrawRun(*run);
                         h.ledger.ExtendDrawRun(*run, hook, kCaller); // counted, not yet published
                     });
        REQUIRE(run.has_value());
        std::atomic<bool> sealed{ false };
        std::thread       boundary([&]
                                   {
                                 h.ledger.AcquireDevice(); // another thread's event seals the run
                                 sealed.store(true);
                                   });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        UNSCOPED_INFO("the event waits for the producer to publish");
        REQUIRE(!sealed.load());
        bool joined = true;
        producer.Run([&]
                     {
                         // The seal bit is already set: nothing more joins while the event waits.
                         joined = h.ledger.ExtendDrawRun(*run, hook, kCaller);
                     });
        REQUIRE(!joined);
        producer.Run([&]
                     {
                         h.ledger.PublishDrawRun(*run);
                     });
        boundary.join();
        REQUIRE(sealed.load());
        // The seal fixed two draws, so settling two releases the span's hold.
        const CompletionLedger::DrawRunDraw one[] = { admittedDraw(5) }, two[] = { admittedDraw(5), admittedDraw(6) };
        UNSCOPED_INFO("the event counted both draws, and settling fewer leaves the hold");
        REQUIRE(h.ledger.SettleDrawRunPrefix(*run, one));
        REQUIRE(h.ledger.Snapshot().oldestRecord == "draw indexed_up from 0x82303e40 awaiting 1 of 2 run draw verdicts");
        REQUIRE(h.ledger.SettleDrawRunPrefix(*run, std::span(two).subspan(1)));
        REQUIRE(h.ledger.Snapshot().oldestRecord == "awaiting CP_RB_WPTR kick");
        // An event on the producing thread itself, between extend and publish, does not wait.
        Harness own(NativeDrawMode::Strict, true, reserved);
        Worker  alone;
        bool    finished = false;
        alone.Run([&]
                  {
                      const auto mine = own.ledger.BeginDrawRun(hook, kCaller);
                      own.ledger.ExtendDrawRun(*mine, hook, kCaller);
                      finished = true;
                      own.ledger.Fence(kBlock, 3, 0x40);
                  });
        REQUIRE(finished);
    }
}

// Draws join while another thread's event seals the run: the draws counted at
// the seal are exactly those the producer saw accepted and published.
void testDrawRunSealRace()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (int round = 0; round < 50; ++round)
    {
        Harness                                  h;
        Worker                                   producer;
        std::optional<CompletionLedger::DrawRun> run;
        std::atomic<std::uint64_t>               joined{ 1 };
        std::atomic<bool>                        started{ false };
        producer.Run([&]
                     {
                         run = h.ledger.BeginDrawRun(hook, kCaller);
                     });
        REQUIRE(run.has_value());
        std::thread sealer([&]
                           {
                               while (!started.load())
                                   std::this_thread::yield();
                               h.ledger.AcquireDevice();
                           });
        producer.Run([&]
                     {
                         h.ledger.PublishDrawRun(*run);
                         started.store(true);
                         while (h.ledger.ExtendDrawRun(*run, hook, kCaller))
                         {
                             joined.fetch_add(1);
                             h.ledger.PublishDrawRun(*run);
                         }
                     });
        sealer.join();
        UNSCOPED_INFO("the ledger event sealed the run");
        REQUIRE(!h.ledger.ExtendDrawRun(*run, hook, kCaller));
        UNSCOPED_INFO("the producer's count matches the draws that joined");
        REQUIRE(h.ledger.SealDrawRun(*run, joined.load()));
    }
}

// ---- Lane wiring: the draws of a run settle through their shared record, each by its own handle.

CompletionLedger::DetachedDraw runDraw(const CompletionLedger::DrawRun& run, std::uint64_t ordinal)
{
    return CompletionLedger::RunDrawHandle(run, ordinal);
}

// A run of `draws` draws, each published, opened on the calling thread as the lane opens one.
std::optional<CompletionLedger::DrawRun> openPublishedRun(Harness& h, int draws, NativeDrawHook hook = NativeDrawHook::IndexedUp, std::uint32_t caller = kCaller)
{
    auto run = h.ledger.BeginDrawRun(hook, caller, true);
    REQUIRE(run.has_value());
    for (int i = 1; i < draws; ++i)
    {
        std::uint64_t ordinal = 0;
        REQUIRE(h.ledger.ExtendDrawRun(*run, hook, caller, &ordinal));
        REQUIRE(ordinal == static_cast<std::uint64_t>(i));
        h.ledger.PublishDrawRun(*run);
    }
    return run;
}

std::string owedText(std::uint64_t owed, std::uint64_t joined, std::uint32_t caller = kCaller)
{
    return std::format("draw indexed_up from {:#010x} awaiting {} of {} run draw verdicts", caller, owed, joined);
}

// Runs `body` on a thread and says whether it returned within `limit`. A body that hangs leaves its thread
// behind (detached), so the test reports the hang instead of waiting on it.
bool returnsWithin(std::chrono::milliseconds limit, std::function<void()> body)
{
    auto        done   = std::make_shared<std::promise<void>>();
    auto        result = done->get_future();
    std::thread thread([done, body = std::move(body)]
                       {
                           body();
                           done->set_value();
                       });
    if (result.wait_for(limit) == std::future_status::ready)
    {
        thread.join();
        return true;
    }
    thread.detach();
    return false;
}

// A ledger whose failure callback is counted, with the publish limit short enough for a test to pass it.
struct TimeoutLedger
{
    FakeSink                   sink;
    FakeDraws                  draws;
    std::mutex                 mutex;
    std::vector<LedgerFailure> failures;
    CompletionLedger           ledger;

    explicit TimeoutLedger(bool failing = true)
    : ledger(LedgerConfig{ .mode   = NativeDrawMode::Strict,
                           .sink   = &sink,
                           .draws  = &draws,
                           .failed = [this](const LedgerFailure& failure)
                           {
                               std::lock_guard lock(mutex);
                               failures.push_back(failure);
                           },
                           .reservedDrawSlot      = true,
                           .failRunPublishTimeout = failing,
                           .runPublishLimit       = std::chrono::milliseconds(30) })
    {
        ledger.BeginRingEpoch();
        ledger.RegisterWriteback(kWriteback);
    }

    // The failures that are the publish timeout.
    std::vector<LedgerFailure> Failures()
    {
        std::lock_guard            lock(mutex);
        std::vector<LedgerFailure> timeouts;
        for (const auto& failure : failures)
            if (failure.detail.starts_with("draw_run_publish_timeout"))
                timeouts.push_back(failure);
        return timeouts;
    }

    std::size_t AllFailures()
    {
        std::lock_guard lock(mutex);
        return failures.size();
    }
};

// A draw of a run fails alone: only it fails the session, a refused one by its verdict and an unwound one as
// abandoned, whichever ordinal it holds, and the others still settle.
void testDrawRunWiringFailureAtOrdinal()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    constexpr int  n    = 4;
    for (const bool reserved : { false, true })
    {
        for (int k = 0; k < n; ++k)
        {
            for (const bool refused : { false, true })
            {
                Harness    h(NativeDrawMode::Strict, true, reserved);
                const auto run = openPublishedRun(h, n);
                h.ledger.Kick(0x10);
                UNSCOPED_INFO(std::format("reserved {} ordinal {} refused {}", reserved, k, refused));
                REQUIRE(h.ledger.Snapshot().oldestRecord == owedText(n, n));
                for (int i = 0; i < n; ++i)
                {
                    if (i == k && !refused)
                        h.ledger.AbandonDraw(runDraw(*run, i));
                    else
                        h.ledger.FinishDraw(runDraw(*run, i), static_cast<std::uint64_t>(i + 1), hook, kCaller, i == k ? std::optional<NativeDrawReason>(NativeDrawReason::NoNativeRoute) : std::nullopt);
                }
                REQUIRE(h.failures.size() == 1);
                if (refused)
                    REQUIRE(h.failures[0].detail.starts_with("draw indexed_up from"));
                else
                    REQUIRE(h.failures[0].detail == "draw_abandoned");
                // Every draw settled, the failing one included: the run no longer holds anything.
                REQUIRE((run->control->released && run->control->settled == n));
            }
        }
        // Every draw settles with a verdict: no failure, and the run no longer holds the span.
        Harness    h(NativeDrawMode::Strict, true, reserved);
        const auto run = openPublishedRun(h, n);
        h.ledger.Kick(0x10);
        for (int i = 0; i < n; ++i)
            h.ledger.FinishDraw(runDraw(*run, i), static_cast<std::uint64_t>(i + 1), hook, kCaller, std::nullopt);
        REQUIRE(h.failures.empty());
        REQUIRE(h.ledger.Snapshot().oldestRecord != owedText(n, n));
    }
}

// A draw settled twice, or one that never joined, fails the session, whether or not the run's other draws are
// settled: a duplicate neither counts toward the draws owed nor lets the hold go early, and a run that
// finished still sees an extra settle.
void testDrawRunWiringDuplicateAndOverrun()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    {
        Harness    h;
        const auto run = openPublishedRun(h, 2);
        h.ledger.Kick(0x10);
        h.ledger.FinishDraw(runDraw(*run, 0), 1, hook, kCaller, std::nullopt);
        h.ledger.FinishDraw(runDraw(*run, 0), 2, hook, kCaller, std::nullopt);
        REQUIRE(h.failures.size() == 1);
        REQUIRE(h.failures[0].detail.starts_with("draw_run_overrun"));
        UNSCOPED_INFO("the duplicate settled nothing: one draw is still owed");
        REQUIRE((!run->control->released && run->control->settled == 1));
    }
    {
        Harness    h;
        const auto run = openPublishedRun(h, 1);
        h.ledger.Kick(0x10);
        h.ledger.FinishDraw(runDraw(*run, 0), 1, hook, kCaller, std::nullopt);
        REQUIRE((h.failures.empty() && run->control->released));
        UNSCOPED_INFO("a settle after the run released its hold is still counted against it");
        h.ledger.FinishDraw(runDraw(*run, 0), 2, hook, kCaller, std::nullopt);
        REQUIRE((h.failures.size() == 1 && h.failures[0].detail.starts_with("draw_run_overrun")));
    }
    {
        // A draw beyond those joined, a run still open and one draw joined.
        Harness    h;
        const auto run = openPublishedRun(h, 1);
        h.ledger.FinishDraw(runDraw(*run, 1), 1, hook, kCaller, std::nullopt);
        REQUIRE((h.failures.size() == 1 && h.failures[0].detail.starts_with("draw_run_overrun")));
        REQUIRE(run->control->settled == 0);
    }
}

// A sealing event on another thread waits for a draw the producer counted and has not published, for each event
// kind; it proceeds on the publish and sees the draw counted.
void testDrawRunWiringSealWaitsForPublish()
{
    constexpr auto hook                          = NativeDrawHook::IndexedUp;
    using Event                                  = std::function<void(Harness&)>;
    const std::pair<const char*, Event> events[] = {
        { "kick", [](Harness& h)
          {
              h.ledger.Kick(0x10);
          } },
        { "fence", [](Harness& h)
          {
              h.ledger.Fence(kBlock, 3, 0x40);
          } },
        { "draw", [](Harness& h)
          {
              h.ledger.BeginDraw(hook, kCaller + 4);
          } },
        { "begin close", [](Harness& h)
          {
              h.ledger.BeginClose();
          } },
    };
    for (const auto& [name, event] : events)
    {
        Harness                                  h;
        Worker                                   producer;
        std::optional<CompletionLedger::DrawRun> run;
        bool                                     extended = false;
        producer.Run([&]
                     {
                         run      = h.ledger.BeginDrawRun(hook, kCaller, true);
                         extended = h.ledger.ExtendDrawRun(*run, hook, kCaller);
                     });
        REQUIRE((run && extended));
        std::atomic<bool> done{ false };
        std::thread       sealer([&]
                                 {
                               event(h);
                               done.store(true);
                                 });
        // Sealed means the sealer is inside the event, spinning on the draw that is counted and unpublished.
        while (!(run->control->word.load(std::memory_order_acquire) & CompletionLedger::DrawRunControl::kSealed))
            std::this_thread::yield();
        UNSCOPED_INFO(name);
        REQUIRE(!done.load());
        producer.Run([&]
                     {
                         h.ledger.PublishDrawRun(*run);
                     });
        sealer.join();
        REQUIRE(done.load());
        REQUIRE((run->control->word.load() >> 2) == 2);
    }
}

// The first draw is counted as published when BeginDrawRun returns: its caller can take the ledger lock while
// delivering failures, so no sealing event may wait on it. A run opened without that is published by the
// producer afterwards, and the event does wait.
void testDrawRunWiringFirstDrawPublished()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    {
        TimeoutLedger                            t;
        Worker                                   producer;
        std::optional<CompletionLedger::DrawRun> run;
        producer.Run([&]
                     {
                         run = t.ledger.BeginDrawRun(hook, kCaller, true);
                     });
        REQUIRE(run.has_value());
        REQUIRE(!(run->control->word.load() & CompletionLedger::DrawRunControl::kPublishing));
        // The producer never calls the ledger again, as a producer blocked on the ledger lock would not: the
        // events of another thread do not wait for it, and so do not time out.
        std::thread([&]
                    {
                        t.ledger.Kick(0x10);
                        t.ledger.BeginClose();
                    })
            .join();
        REQUIRE(t.Failures().empty());
    }
    {
        TimeoutLedger                            t;
        Worker                                   producer;
        std::optional<CompletionLedger::DrawRun> run;
        producer.Run([&]
                     {
                         run = t.ledger.BeginDrawRun(hook, kCaller);
                     });
        REQUIRE((run && (run->control->word.load() & CompletionLedger::DrawRunControl::kPublishing)));
        std::thread([&]
                    {
                        t.ledger.Kick(0x10);
                    })
            .join();
        UNSCOPED_INFO("the unpublished first draw is waited for, and its absence is the timeout");
        REQUIRE(t.Failures().size() == 1);
    }
}

// With the failing option, a counted draw that is never published fails the session once the limit passes;
// without it the event goes on, as before. The verdict is the session's one failure, whichever event sealed.
void testDrawRunWiringPublishTimeout()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (const bool failing : { true, false })
    {
        TimeoutLedger                            t(failing);
        Worker                                   producer;
        std::optional<CompletionLedger::DrawRun> run;
        bool                                     extended = false;
        producer.Run([&]
                     {
                         run      = t.ledger.BeginDrawRun(hook, kCaller, true);
                         extended = t.ledger.ExtendDrawRun(*run, hook, kCaller);
                     });
        REQUIRE(extended);
        t.ledger.Kick(0x10);
        producer.Run([&]
                     {
                         t.ledger.PublishDrawRun(*run);
                     });
        UNSCOPED_INFO((failing ? "failing option" : "default"));
        const auto failures = t.Failures();
        if (failing)
        {
            REQUIRE(failures.size() == 1);
            REQUIRE(failures[0].detail.starts_with("draw_run_publish_timeout"));
        }
        else
            REQUIRE(failures.empty());
    }
}

// The timeout is delivered, once, by every event that seals, including the ones that raise no failure of their
// own, and a failure the sealing event would raise itself does not replace or repeat it.
void testDrawRunWiringTimeoutDelivery()
{
    constexpr auto hook                          = NativeDrawHook::IndexedUp;
    using Event                                  = std::function<void(CompletionLedger&)>;
    const std::pair<const char*, Event> events[] = {
        { "MarkReplayThread", [](CompletionLedger& l)
          {
              l.MarkReplayThread();
          } },
        { "BeginClose", [](CompletionLedger& l)
          {
              l.BeginClose();
          } },
        { "Close", [](CompletionLedger& l)
          {
              l.Close();
          } },
        { "BeginRingEpoch", [](CompletionLedger& l)
          {
              l.BeginRingEpoch();
          } },
        { "CloseEpochWrites", [](CompletionLedger& l)
          {
              l.CloseEpochWrites();
          } },
        { "Kick", [](CompletionLedger& l)
          {
              l.Kick(0x10);
          } },
        { "Fail", [](CompletionLedger& l)
          {
              l.Fail("other_failure", ProgressKind::Draw, 0, true);
          } },
        { "Suspend", [](CompletionLedger& l)
          {
              l.Suspend();
          } },
    };
    for (const auto& [name, event] : events)
    {
        TimeoutLedger                            t;
        Worker                                   producer;
        std::optional<CompletionLedger::DrawRun> run;
        // Two draws counted, the second never published.
        producer.Run([&]
                     {
                         run = t.ledger.BeginDrawRun(hook, kCaller, true);
                         t.ledger.ExtendDrawRun(*run, hook, kCaller);
                     });
        Worker sealer;
        sealer.Run([&]
                   {
                       event(t.ledger);
                   });
        UNSCOPED_INFO(name);
        const auto failures = t.Failures();
        REQUIRE(failures.size() == 1);
        UNSCOPED_INFO("the timeout is the session's one failure: nothing replaces it or follows it");
        REQUIRE(t.AllFailures() == 1);
    }
}

// A failure the ledger raises for a settle is delivered after the ledger lock is released: a failure callback
// that enters the ledger returns, whether the settle named a draw or a prefix.
void testDrawRunWiringFailureOutsideLock()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (const bool byHandle : { true, false })
    {
        struct Fixture
        {
            FakeSink                          sink;
            FakeDraws                         draws;
            std::atomic<int>                  failures{ 0 };
            std::unique_ptr<CompletionLedger> ledger;
        };

        auto fixture    = std::make_shared<Fixture>();
        fixture->ledger = std::make_unique<CompletionLedger>(LedgerConfig{ .mode   = NativeDrawMode::Strict,
                                                                           .sink   = &fixture->sink,
                                                                           .draws  = &fixture->draws,
                                                                           .failed = [raw = fixture.get()](const LedgerFailure&)
                                                                           {
                                                                               raw->ledger->Snapshot();
                                                                               ++raw->failures;
                                                                           },
                                                                           .reservedDrawSlot = true });
        fixture->ledger->BeginRingEpoch();
        fixture->ledger->RegisterWriteback(kWriteback);
        const bool returned = returnsWithin(std::chrono::seconds(5), [fixture, byHandle]
                                            {
                                                auto&      ledger = *fixture->ledger;
                                                const auto run    = ledger.BeginDrawRun(hook, kCaller, true);
                                                if (byHandle)
                                                    ledger.FinishDraw(CompletionLedger::RunDrawHandle(*run, 1), 1, hook, kCaller, std::nullopt);
                                                else
                                                {
                                                    const CompletionLedger::DrawRunDraw two[] = { admittedDraw(1), admittedDraw(2) };
                                                    ledger.SettleDrawRunPrefix(*run, two);
                                                }
                                            });
        UNSCOPED_INFO((byHandle ? "settle by handle" : "settle by prefix"));
        REQUIRE(returned);
        REQUIRE(fixture->failures.load() == 1);
    }
}

// A callback that clears the hit and kicks before the run's first draw is bound: the draw becomes the thread's
// open draw again where the run opened it, ahead of the kick, so the span it sits in waits for it.
void testDrawRunWiringReopenKeepsOrder()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (const bool reserved : { false, true })
    {
        Harness    h(NativeDrawMode::Strict, true, reserved);
        const auto run = h.ledger.BeginDrawRun(hook, kCaller, true);
        REQUIRE(run.has_value());
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Kick(0x10);
        UNSCOPED_INFO((reserved ? "reserved slot" : "map slot"));
        REQUIRE(h.ledger.ReopenDrawRun(*run));
        UNSCOPED_INFO("the span is kicked and its draw is still owed: it does not release");
        REQUIRE(!h.ledger.Pump());
        REQUIRE(h.sink.Writes().empty());
        // The thread's own finish settles that record, which is not a run's any more.
        h.ledger.FinishDraw(1, hook, kCaller, std::nullopt);
        h.draws.completed = 1;
        REQUIRE(h.ledger.Pump());
        REQUIRE(h.failures.empty());
        REQUIRE(h.ledger.Snapshot().spansReleased == 1);
        // No handle of the reopened run settles anything.
        h.ledger.FinishDraw(runDraw(*run, 0), 2, hook, kCaller, std::nullopt);
        REQUIRE(h.failures.empty());
        // Once a draw joined the run it is not reopened; a run that is gone is not either.
        Harness    other(NativeDrawMode::Strict, true, reserved);
        const auto joined = openPublishedRun(other, 2);
        REQUIRE(!other.ledger.ReopenDrawRun(*joined));
        Harness    gone(NativeDrawMode::Strict, true, reserved);
        const auto lost = openPublishedRun(gone, 1);
        gone.ledger.BeginRingEpoch();
        REQUIRE(!gone.ledger.ReopenDrawRun(*lost));
    }
}

// N joins race one seal: the joined count is the published count, and nothing joins after the seal.
void testDrawRunWiringJoinSealRace()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    for (int round = 0; round < 50; ++round)
    {
        Harness                                  h;
        std::optional<CompletionLedger::DrawRun> run;
        std::atomic<int>                         stage{ 0 };
        std::uint64_t                            joins           = 0;
        bool                                     joinedAfterSeal = false;
        std::thread                              producer([&]
                                                          {
                                 run = h.ledger.BeginDrawRun(hook, kCaller, true);
                                 stage.store(1);
                                 while (h.ledger.ExtendDrawRun(*run, hook, kCaller))
                                 {
                                     h.ledger.PublishDrawRun(*run);
                                     ++joins;
                                 }
                                 joinedAfterSeal = h.ledger.ExtendDrawRun(*run, hook, kCaller);
                                                          });
        while (stage.load() < 1)
            std::this_thread::yield();
        h.ledger.Kick(0x10);
        producer.join();
        const auto word = run->control->word.load();
        UNSCOPED_INFO(std::format("round {} joins {}", round, joins));
        REQUIRE((word & CompletionLedger::DrawRunControl::kSealed));
        REQUIRE(!(word & CompletionLedger::DrawRunControl::kPublishing));
        REQUIRE((word >> 2) == joins + 1);
        REQUIRE(!joinedAfterSeal);
    }
}

// Settles of draws already joined go ahead of the producer's later joins, a settle for each of two runs
// arrives interleaved, and neither run's draws settle on the other.
void testDrawRunWiringSettleAhead()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    {
        Harness    h;
        const auto run = openPublishedRun(h, 1);
        h.ledger.FinishDraw(runDraw(*run, 0), 1, hook, kCaller, std::nullopt);
        REQUIRE(h.ledger.ExtendDrawRun(*run, hook, kCaller));
        h.ledger.PublishDrawRun(*run);
        h.ledger.FinishDraw(runDraw(*run, 1), 2, hook, kCaller, std::nullopt);
        REQUIRE(h.ledger.ExtendDrawRun(*run, hook, kCaller));
        h.ledger.PublishDrawRun(*run);
        h.ledger.Kick(0x10);
        UNSCOPED_INFO("one joined draw is still owed after the kick sealed the run");
        REQUIRE(h.ledger.Snapshot().oldestRecord == owedText(1, 3));
        h.ledger.FinishDraw(runDraw(*run, 2), 3, hook, kCaller, std::nullopt);
        REQUIRE(h.failures.empty());
        REQUIRE(h.ledger.Snapshot().oldestRecord != owedText(1, 3));
    }
    {
        // The hits of a run arrive in any order.
        Harness    h;
        const auto run = openPublishedRun(h, 3);
        h.ledger.Kick(0x10);
        h.ledger.FinishDraw(runDraw(*run, 2), 3, hook, kCaller, std::nullopt);
        h.ledger.FinishDraw(runDraw(*run, 0), 1, hook, kCaller, std::nullopt);
        REQUIRE(h.ledger.Snapshot().oldestRecord == owedText(1, 3));
        h.ledger.FinishDraw(runDraw(*run, 1), 2, hook, kCaller, std::nullopt);
        REQUIRE(h.failures.empty());
        REQUIRE(h.ledger.Snapshot().oldestRecord != owedText(1, 3));
    }
    {
        Harness    h;
        const auto first  = openPublishedRun(h, 2);
        const auto second = openPublishedRun(h, 3, hook, kCaller + 4);
        REQUIRE((first->span != second->span || first->index != second->index));
        h.ledger.Kick(0x10);
        h.ledger.FinishDraw(runDraw(*second, 0), 3, hook, kCaller + 4, std::nullopt);
        h.ledger.FinishDraw(runDraw(*first, 0), 1, hook, kCaller, std::nullopt);
        h.ledger.FinishDraw(runDraw(*second, 1), 4, hook, kCaller + 4, std::nullopt);
        h.ledger.FinishDraw(runDraw(*first, 1), 2, hook, kCaller, std::nullopt);
        UNSCOPED_INFO("the first run is settled and the second still owes a draw");
        REQUIRE(h.ledger.Snapshot().oldestRecord == owedText(1, 3, kCaller + 4));
        h.ledger.FinishDraw(runDraw(*second, 2), 5, hook, kCaller + 4, std::nullopt);
        REQUIRE(h.failures.empty());
        REQUIRE(h.ledger.Snapshot().oldestRecord != owedText(1, 3, kCaller + 4));
    }
}

// The outstanding view says how many verdicts a run owes.
void testDrawRunWiringOwedReported()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    Harness        h;
    const auto     run = openPublishedRun(h, 5);
    h.ledger.Kick(0x10);
    h.ledger.FinishDraw(runDraw(*run, 3), 1, hook, kCaller, std::nullopt);
    UNSCOPED_INFO("a run owing four of five verdicts is not a single draw hold");
    REQUIRE(h.ledger.Snapshot().oldestRecord == owedText(4, 5));
    REQUIRE(h.ledger.Outstanding().blocking == "awaiting 4 of 5 run draw verdicts");
}

// A ring reset and a close with joined draws unsettled: the run's settles after it free the hit and touch
// nothing, and the new epoch is the producer's own.
void testDrawRunWiringResetAndClose()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    {
        Harness    h;
        const auto run = openPublishedRun(h, 3);
        h.ledger.FinishDraw(runDraw(*run, 0), 1, hook, kCaller, std::nullopt);
        h.ledger.BeginRingEpoch();
        h.ledger.RegisterWriteback(kWriteback);
        const int before = h.wakes;
        h.ledger.FinishDraw(runDraw(*run, 1), 2, hook, kCaller, std::nullopt);
        h.ledger.AbandonDraw(runDraw(*run, 2));
        UNSCOPED_INFO("the dropped run's settles do not wake the pump or fail the new epoch");
        REQUIRE((h.wakes == before && h.failures.empty()));
        REQUIRE(!h.ledger.ExtendDrawRun(*run, hook, kCaller));
        h.ledger.BeginDraw(hook, kCaller);
        h.ledger.FinishDraw(9, hook, kCaller, std::nullopt);
        REQUIRE(h.failures.empty());
    }
    {
        Harness    h;
        const auto run = openPublishedRun(h, 3);
        h.ledger.BeginClose();
        REQUIRE_NOTHROW(h.ledger.FinishDraw(runDraw(*run, 0), 1, hook, kCaller, std::nullopt));
        REQUIRE_NOTHROW(h.ledger.AbandonDraw(runDraw(*run, 1)));
        REQUIRE_NOTHROW(h.ledger.Close());
        REQUIRE_NOTHROW(h.ledger.FinishDraw(runDraw(*run, 2), 3, hook, kCaller, std::nullopt));
    }
}

// The same script as individual detached records and as runs: the same completion writes, flushes, releases and
// failures. Variant 0 puts a callback, a fence and a swap between the draws, in two spans; variants 1 and 3 settle the
// draws in reverse, one refused and one unwound, the refused one first in skip mode and the unwound one first in
// strict mode; variant 2 adds a resolve with its image.
void testDrawRunWiringEquivalence()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;

    struct Outcome
    {
        std::vector<Write>         writes;
        std::vector<std::uint64_t> flushed;
        std::uint64_t              spansReleased = 0;
        std::vector<std::string>   failures;
        std::string                unowned;
        bool                       pumped = false;
    };

    const auto play = [&](bool asRuns, int variant)
    {
        Harness                                     h(variant == 1 ? NativeDrawMode::Skip : NativeDrawMode::Strict);
        std::vector<CompletionLedger::DetachedDraw> records;
        std::vector<std::uint32_t>                  callers;
        // The guest's callback handler clears its CPU bit, so a callback retires and the span goes on to its fence.
        h.sink.handler   = clearCpuBit;
        const auto draws = [&](int count, std::uint32_t caller)
        {
            std::optional<CompletionLedger::DrawRun> run;
            for (int i = 0; i < count; ++i)
            {
                callers.push_back(caller);
                if (!asRuns)
                    records.push_back(*h.ledger.BeginDetachedDraw(hook, caller));
                else if (!run)
                {
                    run = h.ledger.BeginDrawRun(hook, caller, true);
                    records.push_back(runDraw(*run, 0));
                }
                else
                {
                    std::uint64_t ordinal = 0;
                    REQUIRE(h.ledger.ExtendDrawRun(*run, hook, caller, &ordinal));
                    h.ledger.PublishDrawRun(*run);
                    records.push_back(runDraw(*run, ordinal));
                }
            }
        };
        std::uint64_t mark = variant == 2 ? 10 : 0;
        if (variant == 2)
        {
            h.draws.image = rerevved::gpu::guest_d3d::GuestResolveImage{ 0x1E3B0000, { 255, 255, 255, 255 } };
            h.ledger.Clear(1);
            h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
            h.ledger.FinishResolve(2, false, false);
        }
        draws(3, kCaller);
        if (variant != 1 && variant != 3)
            h.ledger.Callback(kScratch, kCallback, 0x1234, 0, std::nullopt);
        h.ledger.Fence(kBlock, 3, 0x40);
        draws(2, kCaller + 4);
        if (variant != 1 && variant != 3)
            h.ledger.Swap(0x1000);
        h.ledger.Kick(0x10);
        draws(2, kCaller);
        h.ledger.Kick(0x20);
        // Variant 1 settles from the last draw to the first; the others in order.
        std::vector<std::size_t> order(records.size());
        for (std::size_t i = 0; i < order.size(); ++i)
            order[i] = (variant == 1 || variant == 3) ? order.size() - 1 - i : i;
        // Variant 1 (skip mode) settles the refused draw, then the unwound one, which fails; variant 3 (strict)
        // settles the unwound draw first, which fails before the refused one is reached.
        const std::size_t refused = variant == 1 ? 4 : 2, unwound = variant == 1 ? 2 : 4;
        for (const auto i : order)
        {
            if ((variant == 1 || variant == 3) && i == unwound)
                h.ledger.AbandonDraw(records[i]);
            else if ((variant == 1 || variant == 3) && i == refused)
                h.ledger.FinishDraw(records[i], ++mark, hook, callers[i], NativeDrawReason::NoNativeRoute);
            else
                h.ledger.FinishDraw(records[i], ++mark, hook, callers[i], std::nullopt);
        }
        h.draws.completed = mark;
        Outcome out;
        out.pumped        = h.ledger.Pump();
        out.pumped        = h.ledger.Pump() || out.pumped;
        out.writes        = h.sink.Writes();
        out.flushed       = h.draws.flushed;
        out.spansReleased = h.ledger.Snapshot().spansReleased;
        out.unowned       = h.ledger.Snapshot().unowned;
        for (const auto& failure : h.failures)
            out.failures.push_back(failure.detail);
        return out;
    };
    for (const int variant : { 0, 1, 2, 3 })
    {
        const auto individual = play(false, variant);
        const auto runs       = play(true, variant);
        UNSCOPED_INFO(std::format("variant {}", variant));
        // Strict mode fails on the unwound draw; skip mode only leaves its span unowned.
        if (variant == 3)
            REQUIRE(!individual.failures.empty());
        if (variant == 1)
            REQUIRE(!individual.unowned.empty());
        REQUIRE(runs.failures == individual.failures);
        REQUIRE(runs.unowned == individual.unowned);
        REQUIRE(runs.writes == individual.writes);
        REQUIRE(runs.flushed == individual.flushed);
        REQUIRE(runs.spansReleased == individual.spansReleased);
        REQUIRE(runs.pumped == individual.pumped);
    }
}

// A handle of a run that was cancelled settles nothing of the run that reused its record index.
void testDrawRunWiringStaleHandle()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    Harness        h;
    const auto     first = h.ledger.BeginDrawRun(hook, kCaller, true);
    REQUIRE(first.has_value());
    const auto stale = runDraw(*first, 0);
    REQUIRE(h.ledger.CancelDrawRun(*first));
    const auto second = h.ledger.BeginDrawRun(hook, kCaller, true);
    REQUIRE(second.has_value());
    UNSCOPED_INFO("the cancelled run's record index is the new run's");
    REQUIRE((second->span == first->span && second->index == first->index));
    h.ledger.Kick(0x10);
    h.ledger.FinishDraw(stale, 1, hook, kCaller, std::nullopt);
    h.ledger.AbandonDraw(stale);
    UNSCOPED_INFO("the stale verdicts settled nothing and failed nothing");
    REQUIRE((second->control->settled == 0 && !second->control->released && h.failures.empty()));
    h.ledger.FinishDraw(runDraw(*second, 0), 1, hook, kCaller, std::nullopt);
    REQUIRE((second->control->released && h.failures.empty()));
}

// A closed ledger still says how many verdicts each run owed.
void testDrawRunWiringCloseKeepsOwed()
{
    constexpr auto hook = NativeDrawHook::IndexedUp;
    Harness        h;
    const auto     run = openPublishedRun(h, 3);
    h.ledger.Kick(0x10);
    h.ledger.FinishDraw(runDraw(*run, 1), 1, hook, kCaller, std::nullopt);
    h.ledger.Close();
    UNSCOPED_INFO("the shutdown snapshot keeps joined against settled");
    REQUIRE(h.ledger.Snapshot().oldestRecord == owedText(2, 3));
}

// The failure for a lane draw the ledger could not track is delivered once, whole, and seals the open run.
void testDrawRunWiringBookkeepingFailure()
{
    Harness    h;
    const auto run = openPublishedRun(h, 2);
    h.ledger.FailRunBookkeeping(kCaller);
    h.ledger.FailRunBookkeeping(kCaller);
    REQUIRE(h.failures.size() == 1);
    REQUIRE(h.failures[0].detail == "draw_run_bookkeeping_failed: out of memory");
    UNSCOPED_INFO("the run is sealed: no draw joins it after the failure");
    REQUIRE(!h.ledger.ExtendDrawRun(*run, NativeDrawHook::IndexedUp, kCaller));
}

void testDrawRunWiring()
{
    testDrawRunWiringFailureAtOrdinal();
    testDrawRunWiringDuplicateAndOverrun();
    testDrawRunWiringSealWaitsForPublish();
    testDrawRunWiringFirstDrawPublished();
    testDrawRunWiringPublishTimeout();
    testDrawRunWiringTimeoutDelivery();
    testDrawRunWiringFailureOutsideLock();
    testDrawRunWiringReopenKeepsOrder();
    testDrawRunWiringJoinSealRace();
    testDrawRunWiringSettleAhead();
    testDrawRunWiringOwedReported();
    testDrawRunWiringResetAndClose();
    testDrawRunWiringEquivalence();
    testDrawRunWiringStaleHandle();
    testDrawRunWiringCloseKeepsOwed();
    testDrawRunWiringBookkeepingFailure();
}

void testDrawRuns()
{
    testDrawRunLifecycle();
    testDrawRunCancelRestores();
    testDrawRunSealingEvents();
    testDrawRunRingEpochReset();
    testDrawRunWakes();
    testDrawRunExtendWithoutLock();
    testDrawRunPublicationBoundary();
    testDrawRunSealRace();
    testDrawRunEquivalence();
    testDrawRunWiring();
}

// Outstanding reports what a close would tally and why the oldest owed work waits, and
// changes nothing.
void testOutstanding()
{
    {
        Harness h;
        h.sink.handler = clearCpuBit;
        h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
        h.ledger.FinishDraw(7, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
        h.ledger.Fence(kBlock, 0x25, 0x00C0FFE1);
        h.ledger.Callback(kScratch, kCallback, 0x1234, 0, std::nullopt);
        h.ledger.Kick(0x1F);
        for (int i = 0; i < 3; ++i)
            h.ledger.Pump();
        const auto first  = h.ledger.Outstanding();
        const auto second = h.ledger.Outstanding();
        UNSCOPED_INFO("a span held on its host fence is owed with its callback, and says so");
        REQUIRE((first.tally.spans == 1 && first.tally.callbacks == 1 && first.blocking == "awaiting host fence"));
        UNSCOPED_INFO("reading it twice changes nothing and does not close the ledger");
        REQUIRE((second.blocking == first.blocking && second.tally.spans == 1 && !h.ledger.Snapshot().closedFinal && h.sink.Writes().empty()));
        h.draws.completed = 1;
        h.ledger.Pump();
        const auto done = h.ledger.Outstanding();
        UNSCOPED_INFO("nothing is owed once the host fence completed and the writes ran");
        REQUIRE((done.tally.empty() && done.blocking.empty() && readPointers(h.sink) == std::vector<std::uint32_t>{ 0x1F }));
    }
    {
        Harness h;
        h.ledger.Fence(kBlock, 0x25, 0x00C0FFE1);
        const auto open = h.ledger.Outstanding();
        UNSCOPED_INFO("a record without its kick waits for the guest kick");
        REQUIRE((open.tally.spans == 1 && open.blocking == "awaiting guest kick"));
        h.ledger.Kick(0x1F);
        h.ledger.Pump();
        UNSCOPED_INFO("the kick settles it");
        REQUIRE(h.ledger.Outstanding().tally.empty());
    }
    {
        Harness h;
        h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
        const auto open = h.ledger.Outstanding();
        UNSCOPED_INFO("a resolve whose copy hook has not run waits for the guest copy words");
        REQUIRE((open.tally.resolves == 1 && open.blocking == "awaiting guest copy words"));
    }
    {
        Harness h;
        h.draws.debt->Begin(5);
        h.draws.debt->End(5, true);
        const auto held = h.ledger.Outstanding();
        UNSCOPED_INFO("a held image is owed until its holder writes or drops it");
        REQUIRE((held.tally.images == 1 && held.blocking == "held image"));
        UNSCOPED_INFO("held images alone are owed to no guest work, so they are flagged as the only thing owed");
        REQUIRE((held.imagesOnly && held.tally.guestWorkEmpty() && !held.tally.empty()));
        h.draws.debt->Retire(5);
        UNSCOPED_INFO("the release settles it");
        const auto settled = h.ledger.Outstanding();
        REQUIRE((settled.tally.empty() && !settled.imagesOnly));
    }
    {
        // Held images beside unfinished guest work stay blocking: they are not the only thing owed.
        Harness h;
        h.draws.debt->Begin(5);
        h.draws.debt->End(5, true);
        h.ledger.Resolve(kFrontbufferResolveCall, 0x1E3B0000);
        const auto mixed = h.ledger.Outstanding();
        UNSCOPED_INFO("an image held beside an unfinished resolve is not images only");
        REQUIRE((mixed.tally.images == 1 && mixed.tally.resolves == 1 && !mixed.imagesOnly && !mixed.tally.guestWorkEmpty()));
    }
    {
        // A bookkeeping failure leaves the image counted; the ledger cannot tell it from a hold.
        Harness h;
        h.ledger.Fail("fixture_failure", ProgressKind::Draw, 0, true);
        h.draws.debt->Begin(5);
        h.draws.debt->End(5, true);
        UNSCOPED_INFO("a failed ledger is never images only");
        REQUIRE_FALSE(h.ledger.Outstanding().imagesOnly);
    }
    {
        // A span deferred before it holds any record still waits for its worker submit. The
        // close tally does not count it; the exit receipt does.
        Harness h;
        h.ledger.Defer(kSideBuffer, 0x20);
        const auto deferred = h.ledger.Outstanding();
        UNSCOPED_INFO("an empty deferred span is owed and says what it waits for");
        REQUIRE((deferred.tally.spans == 1 && deferred.blocking == "awaiting worker submit"));
        h.ledger.Close();
        UNSCOPED_INFO("the final close tally has never counted such a span");
        REQUIRE(h.ledger.Snapshot().finalAbandoned.spans == 0);
    }
    {
        Harness h;
        h.ledger.Fail("fixture_failure", ProgressKind::Draw, 0, true);
        const auto failed = h.ledger.Outstanding();
        UNSCOPED_INFO("a failed ledger with nothing left to count still names its failure");
        REQUIRE((failed.tally.empty() && failed.blocking.find("fixture_failure") != std::string::npos));
    }
    {
        Harness h;
        Worker  worker;
        h.sink.handler = clearCpuBit;
        h.ledger.Fence(kBlock, 3, 0x40);
        h.ledger.Kick(0x10);
        h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000006, kFirstPassPredicate);
        h.ledger.Callback(kScratch, kWorkerKick, 0x5000, 0x04000007, std::nullopt, kSideBuffer);
        h.ledger.Fence(kBlock, 9, 0x80, kEndFence);
        h.ledger.Defer(kCoher, 0x10);
        h.ledger.Defer(kSideBuffer, 0x20);
        h.ledger.Defer(kEndFence, 0x8);
        h.ledger.Fence(kBlock, 11, 0xC0);
        h.ledger.Kick(0x30);
        for (int i = 0; i < 4; ++i)
            h.ledger.Pump();
        const auto waiting = h.ledger.Outstanding();
        UNSCOPED_INFO("a bracket without its worker submits waits for them and fabricates nothing");
        REQUIRE((waiting.tally.spans != 0 && waiting.blocking == "awaiting worker submit" && h.sink.interrupts.empty()));
        worker.Submit(h.ledger, kCoher, 0x10, 0x10);
        worker.Submit(h.ledger, kSideBuffer, 0x20, 0x18);
        worker.Submit(h.ledger, kEndFence, 0x8, 0x20);
        for (int i = 0; i < 8; ++i)
            h.ledger.Pump();
        const auto settled = h.ledger.Outstanding();
        UNSCOPED_INFO("the worker retirement settles every owed span in order");
        REQUIRE((settled.tally.empty() && h.failures.empty() && readPointers(h.sink).front() == 0x10));
    }
}

void testTryOutstanding()
{
    Harness h;
    h.sink.handler = clearCpuBit;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(7, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Fence(kBlock, 0x25, 0x00C0FFE1);
    h.ledger.Kick(0x1F);
    for (int i = 0; i < 3; ++i)
        h.ledger.Pump();

    const auto free = h.ledger.TryOutstanding();
    UNSCOPED_INFO("a free ledger answers the same as Outstanding");
    REQUIRE((free.has_value() && free->blocking == h.ledger.Outstanding().blocking && free->tally.spans == 1));

    h.draws.holdCompleted = true;
    std::thread holder([&]
                       {
                           (void)h.ledger.Outstanding();
                       });
    while (!h.draws.inCompleted.load())
        std::this_thread::yield();
    const auto started    = std::chrono::steady_clock::now();
    const auto busy       = h.ledger.TryOutstanding();
    const auto elapsed    = std::chrono::steady_clock::now() - started;
    h.draws.holdCompleted = false;
    holder.join();
    UNSCOPED_INFO("a ledger whose mutex another thread holds reports busy at once");
    REQUIRE((!busy.has_value() && elapsed < std::chrono::milliseconds(20)));
}

TEST_CASE("completion_ledger", "[ctest][completion-ledger][timeout-60]")
{
    testOutstanding();
    testTryOutstanding();
    testGuestImageOrder();
    testHeldGuestImages();
    testImageDebt();
    testGuestImageRuns();
    testCloseDuringImage();
    testResolveCopyGuard();
    testUnsupportedClear();
    testCensusMode();
    testWakeHook();
    testHeldHostFence();
#if REREVVED_DEVELOPER
    testFenceSpanCounters();
    testFenceSpanWithoutDraws();
#endif
    testNoDrawSpanReleasesAtKick();
    testUnownedSpan();
    testStrictDrawFailure();
    testSkipMode();
    testFrontbufferException();
    testGpuWait();
    testSourceOneSequencing();
    testPredicatedCallback();
    testFailures();
    testRingEpochReset();
    testDropDiscardsImages();
    testEpochCloseAccounting();
    testEpochCloseGuards();
    testFinalCloseAccounting();
    testMidEpochFlush();
    testFailureBoundary();
    testCoherBarrier();
    testDisplayWait();
    testDrawVerdictPending();
    testDetachedDraw();
    testCloseDuringInterrupt();
    testUndeliveredInterrupt();
    testCloseWithWorkInFlight();
    testMissingWorkerSubmit();
    testGpuTimestamp();
    testDeferredKick();
    testReplayKicks();
    testReplayFailures();
    testEndTilingSubmissions();
    testReplayMarkLifetime();
    testTiledFrame();
    testTiledListBacklog();
    testDeviceOwnerSwap();
    testDeviceOwnerSwapFailures();
    testDeviceHandoff();
    testReservedDrawSlot();
    testBeginDetachedDraw();
    testReopenDraw();
}

TEST_CASE("completion_ledger_detached_wake", "[ctest][completion-ledger][timeout-60]")
{
    testReservedDetachedWake();
}

// A begin that finds the lock held by Pump is counted under Pump and still takes the ordinary lock.
TEST_CASE("completion_ledger_begin_contention", "[ctest][completion-ledger][timeout-60]")
{
    Harness h(NativeDrawMode::Strict, true, false, true);
    h.ledger.Fence(kBlock, 3, 0x40);
    h.ledger.Kick(0x10);
    std::latch entered(1), release(1);
    bool       parked = false;
    h.draws.writing   = [&]
    {
        if (parked)
            return;
        parked = true;
        entered.count_down();
        release.wait();
    };
    std::optional<CompletionLedger::DetachedDraw> draw;
    std::thread                                   holder([&]
                                                         {
                           h.ledger.Pump();
                                                         });
    entered.wait();
    std::thread recorder([&]
                         {
                             draw = h.ledger.BeginDetachedDraw(NativeDrawHook::IndexedUp, kCaller);
                         });
    // The begin counts itself before it blocks, so this waits for the failed try_lock.
    while (h.ledger.BeginContended() == 0)
        std::this_thread::yield();
    release.count_down();
    holder.join();
    recorder.join();
    h.draws.writing = nullptr;
    REQUIRE(draw.has_value());
    h.ledger.FinishDraw(*draw, 1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    const auto s = h.ledger.Snapshot();
    REQUIRE(s.beginContended == 1);
    REQUIRE(s.beginContendedBySite[static_cast<std::size_t>(LedgerSite::Pump)] == 1);
    REQUIRE(h.failures.empty());
}

// A kicked span with a settled draw, flushed on the first pass; the fixture host has not completed it.
void idleWaitSetup(Harness& h, std::uint32_t fence = 3, std::uint64_t sequence = 1)
{
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    const auto draw = h.ledger.DetachDraw();
    REQUIRE(draw.has_value());
    h.ledger.FinishDraw(*draw, sequence, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Fence(kBlock, fence, 0x40 + fence);
    h.ledger.Kick(0x10);
}

std::uint64_t pumpSkips(Harness& h)
{
    return h.ledger.Snapshot().pumpPassesSkipped;
}

// A pass that ended on the host wait is skipped while the host is short of its target, and runs,
// releasing the span, once it is reached.
TEST_CASE("completion_ledger_pump_idle_skip", "[ctest][completion-ledger][timeout-60]")
{
    Harness h(NativeDrawMode::Strict, true, false, false, true);
    idleWaitSetup(h);
    REQUIRE_FALSE(h.ledger.Pump());
    REQUIRE(pumpSkips(h) == 0);
    REQUIRE_FALSE(h.ledger.Pump());
    REQUIRE_FALSE(h.ledger.Pump());
    REQUIRE(pumpSkips(h) == 2);
    REQUIRE(h.draws.flushed.size() == 1);
    REQUIRE(h.sink.Writes().empty());
    // Draw begins and settles, and readers, do not end the wait.
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    const auto open = h.ledger.DetachDraw();
    REQUIRE(open.has_value());
    h.ledger.FinishDraw(*open, 2, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.ledger.Outstanding();
    h.ledger.TrySnapshot();
    h.ledger.Failure();
    REQUIRE_FALSE(h.ledger.Pump());
    REQUIRE(pumpSkips(h) == 3);
    h.draws.completed = 1;
    REQUIRE(h.ledger.Pump());
    REQUIRE(pumpSkips(h) == 3);
    REQUIRE_FALSE(h.sink.Writes().empty());
    REQUIRE(h.failures.empty());
}

// Each entry that could change what the waiting pass saw bumps the idle record from its own site
// (IdleTagBumps counts only those, not the bumps of fail(), unown() and drop()) and makes the
// next Pump take the lock.
TEST_CASE("completion_ledger_pump_idle_skip_invalidated", "[ctest][completion-ledger][timeout-60]")
{
    struct Context
    {
        std::optional<CompletionLedger::DrawRun> run;
    };

    using Step = std::function<void(Harness&, Context&)>;

    struct Case
    {
        const char* name;
        Step        prepare; // before the idle record is made
        Step        run;     // the entry under test
    };

    const Step none = [](Harness&, Context&)
    {
    };
    const auto drawRun = [](Harness& h, Context& c)
    {
        c.run = h.ledger.BeginDrawRun(NativeDrawHook::IndexedUp, kCaller);
        REQUIRE(c.run.has_value());
    };
    const std::vector<Case> cases{
        { "InvalidateState", none, [](Harness& h, Context&)
          {
              h.ledger.InvalidateState(0x8269BCA8);
          } },
        { "Fence", none, [](Harness& h, Context&)
          {
              h.ledger.Fence(kBlock, 4, 0x44);
          } },
        { "Callback", none, [](Harness& h, Context&)
          {
              h.ledger.Callback(kScratch, kCallback, 0x1234, 0, std::nullopt);
          } },
        { "ScratchWrite", none, [](Harness& h, Context&)
          {
              h.ledger.ScratchWrite(kScratch + 4, 1, 0x10);
          } },
        { "GpuTimestamp", none, [](Harness& h, Context&)
          {
              h.ledger.GpuTimestamp(kScratch + 8, kBlock);
          } },
        { "GpuWait", none, [](Harness& h, Context&)
          {
              h.ledger.GpuWait(kScratch + 8, 1, 0x10);
          } },
        { "Resolve", none, [](Harness& h, Context&)
          {
              h.ledger.Resolve(0x82511000, 0x1E000000);
          } },
        { "FinishResolve", [](Harness& h, Context&)
          {
              h.ledger.Resolve(0x82511000, 0x1E000000);
          },
          [](Harness& h, Context&)
          {
              h.ledger.FinishResolve(0, false, false, "resolve_form_unsupported");
          } },
        { "Clear", none, [](Harness& h, Context&)
          {
              h.ledger.Clear(7);
          } },
        { "Unmodeled", none, [](Harness& h, Context&)
          {
              h.ledger.Unmodeled(0x10);
          } },
        { "Barrier", none, [](Harness& h, Context&)
          {
              h.ledger.Barrier(0x10);
          } },
        { "Swap", none, [](Harness& h, Context&)
          {
              h.ledger.Swap(0x1000);
          } },
        { "Kick", none, [](Harness& h, Context&)
          {
              h.ledger.Kick(0x30);
          } },
        { "TiledProgress", none, [](Harness& h, Context&)
          {
              h.ledger.TiledProgress(ProgressKind::Callback, 0x10);
          } },
        { "TiledSegment", none, [](Harness& h, Context&)
          {
              h.ledger.TiledSegment(0x1000, 4);
          } },
        { "BeginTiledList", none, [](Harness& h, Context&)
          {
              h.ledger.BeginTiledList();
          } },
        { "Defer", none, [](Harness& h, Context&)
          {
              h.ledger.Defer(0x1000, 4);
          } },
        { "MarkReplayThread", none, [](Harness& h, Context&)
          {
              h.ledger.MarkReplayThread();
          } },
        { "Suspend", none, [](Harness& h, Context&)
          {
              h.ledger.Suspend();
          } },
        { "Resume", none, [](Harness& h, Context&)
          {
              h.ledger.Resume();
          } },
        { "AcquireDevice", none, [](Harness& h, Context&)
          {
              h.ledger.AcquireDevice();
          } },
        { "ReleaseDevice", none, [](Harness& h, Context&)
          {
              h.ledger.ReleaseDevice();
          } },
        { "BeginDeviceOwnerSwap", none, [](Harness& h, Context&)
          {
              h.ledger.BeginDeviceOwnerSwap();
          } },
        { "EndDeviceOwnerSwap", none, [](Harness& h, Context&)
          {
              h.ledger.EndDeviceOwnerSwap();
          } },
        { "ReplaySubmit", none, [](Harness& h, Context&)
          {
              h.ledger.ReplaySubmit(0x1000, 4, 0x2);
          } },
        { "DirectSubmit", none, [](Harness& h, Context&)
          {
              h.ledger.DirectSubmit(0x1000, 4);
          } },
        // A direct submit is pending, so the seal takes it and opens a new span.
        { "SilentSubmit", [](Harness& h, Context&)
          {
              h.ledger.Fence(kBlock, 7, 0x70, kEndFence);
              h.ledger.DirectSubmit(kEndFence, 0x20);
          },
          [](Harness& h, Context&)
          {
              h.ledger.SilentSubmit();
          } },
        { "RequestFence", none, [](Harness& h, Context&)
          {
              h.ledger.RequestFence(3, kBlock);
          } },
        { "Fail", none, [](Harness& h, Context&)
          {
              h.ledger.Fail("fixture_failure", ProgressKind::Draw, 0);
          } },
        { "RegisterWriteback", none, [](Harness& h, Context&)
          {
              h.ledger.RegisterWriteback(kWriteback);
          } },
        { "CloseEpochWrites", none, [](Harness& h, Context&)
          {
              h.ledger.CloseEpochWrites();
          } },
        { "BeginRingEpoch", none, [](Harness& h, Context&)
          {
              h.ledger.BeginRingEpoch();
          } },
        { "BeginClose", none, [](Harness& h, Context&)
          {
              h.ledger.BeginClose();
          } },
        { "Close", none, [](Harness& h, Context&)
          {
              h.ledger.Close();
          } },
        { "BeginDrawRun", none, [](Harness& h, Context& c)
          {
              c.run = h.ledger.BeginDrawRun(NativeDrawHook::IndexedUp, kCaller);
          } },
        { "SealDrawRun", drawRun, [](Harness& h, Context& c)
          {
              h.ledger.SealDrawRun(*c.run, 1);
          } },
        { "SettleDrawRunPrefix", [&](Harness& h, Context& c)
          {
              drawRun(h, c);
              h.ledger.SealDrawRun(*c.run, 1);
          },
          [](Harness& h, Context& c)
          {
              const CompletionLedger::DrawRunDraw draws[]{ { 1, NativeDrawHook::IndexedUp, kCaller, std::nullopt, {}, false } };
              h.ledger.SettleDrawRunPrefix(*c.run, draws);
          } },
        { "CancelDrawRun", drawRun, [](Harness& h, Context& c)
          {
              h.ledger.CancelDrawRun(*c.run);
          } },
    };
    for (const auto& entry : cases)
    {
        Harness h(NativeDrawMode::Strict, true, false, false, true);
        Context context;
        idleWaitSetup(h);
        entry.prepare(h, context);
        h.ledger.Pump();
        h.ledger.Pump();
        UNSCOPED_INFO(std::format("{}: the idle record was made before the entry", entry.name));
        REQUIRE(pumpSkips(h) == 1);
        const auto bumps = h.ledger.IdleTagBumps();
        entry.run(h, context);
        UNSCOPED_INFO(std::format("{}: the entry bumps the idle record from its own site", entry.name));
        REQUIRE(h.ledger.IdleTagBumps() > bumps);
        h.ledger.Pump();
        UNSCOPED_INFO(std::format("{}: the next Pump took the lock", entry.name));
        REQUIRE(pumpSkips(h) == 1);
    }
}

// The draw begin, reopen and settle entries do not end the wait and do not change what the pass that
// finally runs releases.
TEST_CASE("completion_ledger_pump_idle_skip_exempt", "[ctest][completion-ledger][timeout-60]")
{
    using Hook = NativeDrawHook;
    using Step = std::function<void(Harness&)>;

    struct Case
    {
        const char* name;
        Step        entries;
        // Pump calls that skip after the entries: an abandon unowns its record, and unown()
        // bumps the idle record unconditionally, so the next Pump takes the lock.
        std::uint64_t skipsAfter;
    };

    const std::vector<Case> cases{
        { "BeginDetachedDraw then AbandonDraw", [](Harness& h)
          {
              const auto draw = h.ledger.BeginDetachedDraw(Hook::IndexedUp, kCaller);
              REQUIRE(draw.has_value());
              h.ledger.AbandonDraw(*draw);
          },
          1 },
        { "BeginDetachedDraw then FinishDraw", [](Harness& h)
          {
              const auto draw = h.ledger.BeginDetachedDraw(Hook::IndexedUp, kCaller);
              REQUIRE(draw.has_value());
              h.ledger.FinishDraw(*draw, 2, Hook::IndexedUp, kCaller, std::nullopt);
          },
          2 },
        { "BeginDetachedDraw, ReopenDraw, FinishDraw", [](Harness& h)
          {
              const auto draw = h.ledger.BeginDetachedDraw(Hook::IndexedUp, kCaller);
              REQUIRE(draw.has_value());
              h.ledger.ReopenDraw(*draw);
              h.ledger.FinishDraw(2, Hook::IndexedUp, kCaller, std::nullopt);
          },
          2 },
        { "BeginDraw, DetachDraw, FinishDraw", [](Harness& h)
          {
              h.ledger.BeginDraw(Hook::IndexedUp, kCaller);
              const auto draw = h.ledger.DetachDraw();
              REQUIRE(draw.has_value());
              h.ledger.FinishDraw(*draw, 2, Hook::IndexedUp, kCaller, std::nullopt);
          },
          2 },
    };
    for (const auto& entry : cases)
    {
        std::string transcripts[2];
        for (const bool skip : { false, true })
        {
            Harness h(NativeDrawMode::Strict, true, false, false, skip);
            idleWaitSetup(h);
            h.ledger.Pump();
            h.ledger.Pump();
            const auto bumps = h.ledger.IdleTagBumps();
            entry.entries(h);
            UNSCOPED_INFO(std::format("{}: no bump from the draw entries", entry.name));
            REQUIRE(h.ledger.IdleTagBumps() == bumps);
            h.ledger.Pump();
            if (skip)
            {
                UNSCOPED_INFO(std::format("{}: the skip count after the entries", entry.name));
                REQUIRE(pumpSkips(h) == entry.skipsAfter);
            }
            transcripts[skip] = observe(h);
        }
        UNSCOPED_INFO(entry.name);
        REQUIRE(transcripts[0] == transcripts[1]);
    }
}

// The skip changes no write, flush or failure.
TEST_CASE("completion_ledger_pump_idle_skip_transcript", "[ctest][completion-ledger][timeout-60]")
{
    for (const auto mode : { NativeDrawMode::Strict, NativeDrawMode::Skip, NativeDrawMode::Census })
    {
        const auto run = [&](bool skip)
        {
            Harness h(mode, true, false, false, skip);
            idleWaitSetup(h);
            for (int i = 0; i < 3; ++i)
                h.ledger.Pump();
            h.draws.completed = 1;
            h.ledger.Pump();
            idleWaitSetup(h, 4, 2);
            for (int i = 0; i < 3; ++i)
                h.ledger.Pump();
            const auto skipped = h.ledger.Snapshot().pumpPassesSkipped;
            // Census mode never skips: its pass end drains census forms.
            const bool expectSkips = skip && mode != NativeDrawMode::Census;
            REQUIRE((expectSkips ? skipped > 0 : skipped == 0));
            return observe(h);
        };
        REQUIRE(run(false) == run(true));
    }
}

// A skipped poll parked inside the source keeps ledger-side polls out: an epoch settlement waits
// for it and reads the current count, not the old one a lost source try-lock would give.
TEST_CASE("completion_ledger_pump_idle_skip_poll_gate", "[ctest][completion-ledger][timeout-60]")
{
    Harness h(NativeDrawMode::Strict, true, false, false, true);
    idleWaitSetup(h);
    h.ledger.Pump();
    h.ledger.Pump();
    REQUIRE(pumpSkips(h) == 1);
    h.draws.modelSourceLock = true;
    h.draws.staleValue      = 0;
    h.draws.parkedReturn    = 0;
    h.draws.completed       = 1;
    h.draws.holdCompleted   = true;
    std::thread poll([&]
                     {
                         h.ledger.Pump();
                     });
    while (!h.draws.inCompleted.load())
        std::this_thread::yield();
    std::thread close([&]
                      {
                          h.ledger.CloseEpochWrites();
                      });
    // Released only once the settlement's poll is queued behind the parked one on the gate.
    while (h.ledger.PollGateWaits() == 0)
        std::this_thread::yield();
    h.draws.holdCompleted = false;
    poll.join();
    close.join();
    h.draws.modelSourceLock = false;
    UNSCOPED_INFO("the settlement saw the host reach the target and wrote the span's RPTR");
    REQUIRE(std::ranges::any_of(h.sink.Writes(),
                                [](const auto& write)
                                {
                                    return write.first == kWriteback;
                                }));
    REQUIRE(pumpSkips(h) == 2);
    REQUIRE(h.failures.empty());
}

// TryOutstanding never waits for a poll in progress: it reports busy, as for a held ledger mutex.
TEST_CASE("completion_ledger_pump_idle_skip_try_outstanding_busy", "[ctest][completion-ledger][timeout-60]")
{
    Harness h(NativeDrawMode::Strict, true, false, false, true);
    idleWaitSetup(h);
    h.ledger.Pump();
    h.ledger.Pump();
    h.draws.parkedReturn  = 0;
    h.draws.holdCompleted = true;
    std::thread poll([&]
                     {
                         h.ledger.Pump();
                     });
    while (!h.draws.inCompleted.load())
        std::this_thread::yield();
    REQUIRE_FALSE(h.ledger.TryOutstanding().has_value());
    REQUIRE(h.ledger.TrySnapshot().has_value());
    h.draws.holdCompleted = false;
    poll.join();
    REQUIRE(h.ledger.TryOutstanding().has_value());
}

TEST_CASE("completion_ledger_draw_runs", "[ctest][completion-ledger][timeout-60]")
{
    testDrawRuns();
}
