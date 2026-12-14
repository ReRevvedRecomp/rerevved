#include "gpu/completion/completion_ledger.h"
#include "gpu/guest_d3d/draw_run_tally.h"

#include "ledger_draw_run_doubles.h"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

using namespace rerevved::gpu::completion;
using namespace rerevved::gpu::guest_d3d;

namespace
{

constexpr std::uint32_t  kBlock     = 0x1FC9C000;
constexpr std::uint32_t  kWriteback = kBlock + kReadPointerOffset;
constexpr std::uint32_t  kCaller    = 0x82303E40;
constexpr NativeDrawHook kHook      = NativeDrawHook::IndexedUp;

using rerevved::tests::ledger_draw_run::NullDraws;
using rerevved::tests::ledger_draw_run::NullSink;

// The ledger as the lane runs it: the reused draw slot on.
struct Fixture
{
    NullSink         sink;
    NullDraws        draws;
    CompletionLedger ledger;

    Fixture()
    : ledger(LedgerConfig{ .mode = NativeDrawMode::Strict, .sink = &sink, .draws = &draws, .reservedDrawSlot = true })
    {
        ledger.BeginRingEpoch();
        ledger.RegisterWriteback(kWriteback);
    }
};

using Clock = std::chrono::steady_clock;

// Every variant draws this many per ledger, a multiple of the run lengths 1, 5, 8 and 17.
constexpr int kDraws      = 2720;
constexpr int kRepeats    = 25; // fresh ledgers per measurement, the least time kept
constexpr int kWarmRepeat = 3;
// A contended sample needs the reader to have read the control word at least once per this many timed draws
// (it spins, so it normally reads many times per draw; this only rejects a reader that was not running).
constexpr int kDrawsPerReaderRead = 16;
// Samples a measurement may discard as invalid, and the fewest valid ones it needs.
constexpr int kMaxInvalid = 10;
constexpr int kMinValid   = 10;

double nanoseconds(Clock::time_point from, Clock::time_point to)
{
    return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
}

// What the worker's settle does to a run: read its control word. It reads the producer's current run
// continuously, the worst case for the line the producer's extends write, and counts its reads so a sample
// can show the reader was reading while it was timed.
class WordReader
{
public:
    explicit WordReader(bool enabled)
    : enabled(enabled)
    {
        if (!enabled)
            return;
        thread = std::thread([this]
                             {
                                 std::uint64_t sum = 0, count = 0;
                                 ready.store(true);
                                 while (!stop.load(std::memory_order_relaxed))
                                 {
                                     if (const auto* control = current.load(std::memory_order_acquire))
                                     {
                                         sum += control->word.load(std::memory_order_acquire) >> 2;
                                         reads.store(++count, std::memory_order_relaxed);
                                     }
                                 }
                                 sink.store(sum);
                             });
        while (!ready.load())
            std::this_thread::yield();
    }

    ~WordReader()
    {
        stop.store(true);
        if (thread.joinable())
            thread.join();
    }

    void Follow(const CompletionLedger::DrawRunControl* control) noexcept
    {
        current.store(control, std::memory_order_release);
    }

    std::uint64_t Reads() const noexcept
    {
        return reads.load(std::memory_order_relaxed);
    }

    bool Enabled() const noexcept
    {
        return enabled;
    }

private:
    bool                                                 enabled;
    std::atomic<const CompletionLedger::DrawRunControl*> current{ nullptr };
    std::atomic<bool>                                    ready{ false }, stop{ false };
    alignas(64) std::atomic<std::uint64_t> reads{ 0 };
    std::atomic<std::uint64_t> sink{ 0 };
    std::thread                thread;
};

// Nanoseconds for `runs` runs of `length` draws on one thread: BeginDrawRun and PublishDrawRun for the
// first draw, then ExtendDrawRun and PublishDrawRun for each further one. The least over fresh ledgers, after
// warm-up passes; `reader` adds the worker-side read of the control word. A timed sample in which the reader
// read too rarely is invalid and is retried, a bounded number of times; too few valid samples fail `ok`. A length of 1 is the baseline: the same runs, no joins, so the
// ledger holds the same records as the variant it is taken from.
double timeRuns(int runs, int length, bool reader, bool& ok)
{
    double best    = std::numeric_limits<double>::max();
    int    valid   = 0;
    int    invalid = 0;
    for (int attempt = 0; valid < kRepeats && invalid <= kMaxInvalid; ++attempt)
    {
        const bool                             warmUp  = attempt < kWarmRepeat;
        auto                                   fixture = std::make_unique<Fixture>();
        auto&                                  ledger  = fixture->ledger;
        std::vector<CompletionLedger::DrawRun> kept;
        kept.reserve(static_cast<std::size_t>(runs));
        WordReader watcher(reader);
        const auto readsAtStart = watcher.Reads();
        const auto start        = Clock::now();
        for (int r = 0; r < runs; ++r)
        {
            auto run = ledger.BeginDrawRun(kHook, kCaller);
            if (!run)
            {
                ok = false;
                return 0;
            }
            kept.push_back(std::move(*run));
            const auto& open = kept.back();
            watcher.Follow(open.control.get());
            ledger.PublishDrawRun(open);
            for (int i = 1; i < length; ++i)
            {
                ok &= ledger.ExtendDrawRun(open, kHook, kCaller);
                ledger.PublishDrawRun(open);
            }
        }
        // Read before the clock stops, so the count is the reads made inside the timed window.
        const auto readsAtStop = watcher.Reads();
        const auto stop        = Clock::now();
        watcher.Follow(nullptr);
        if (warmUp)
            continue;
        if (watcher.Enabled() && (readsAtStop - readsAtStart) < static_cast<std::uint64_t>(runs) * length / kDrawsPerReaderRead + 1)
        {
            ++invalid;
            continue;
        }
        ++valid;
        best = std::min(best, nanoseconds(start, stop));
    }
    if (valid < kMinValid)
    {
        std::printf("ledger_draw_run_bench: only %d valid samples (%d invalid) for runs %d, length %d, reader %d\n", valid, invalid, runs, length, reader ? 1 : 0);
        ok = false;
    }
    return best;
}

double timeDetached(bool& ok)
{
    double best = std::numeric_limits<double>::max();
    for (int rep = -kWarmRepeat; rep < kRepeats; ++rep)
    {
        auto       fixture = std::make_unique<Fixture>();
        auto&      ledger  = fixture->ledger;
        const auto start   = Clock::now();
        for (int i = 0; i < kDraws; ++i)
            ok &= ledger.BeginDetachedDraw(kHook, kCaller).has_value();
        const auto stop = Clock::now();
        if (rep >= 0)
            best = std::min(best, nanoseconds(start, stop));
    }
    return best;
}

constexpr double kGateNanoseconds = 40.0;

} // namespace

// Cost of a draw that joins an open run (extend and publish) against a draw that takes its own record, on
// one thread with a warm ledger, the reused draw slot on and a second thread reading the run's control word
// as the worker's settle does. Each length's joins are taken from the same run count with no joins, so the
// ledgers hold the same records. Samples whose reader read too rarely are retried; too few valid ones fail the test. Run by name; it is not
// part of the default set.
TEST_CASE("ledger_draw_run_bench", "[.][completion-ledger][ledger-draw-run-bench][timeout-300]")
{
    bool ok = true;

    const double detached = timeDetached(ok) / kDraws;
    std::printf("ledger_draw_run_bench: BeginDetachedDraw %.1f ns/draw\n", detached);

    bool pass = true;
    for (const int length : { 5, 8, 17 })
    {
        const int    runs    = kDraws / length;
        const double perRun  = timeRuns(runs, 1, true, ok) / runs;
        const double perRunQ = timeRuns(runs, 1, false, ok) / runs;
        const double total   = timeRuns(runs, length, true, ok);
        const double alone   = timeRuns(runs, length, false, ok);
        const double joins   = static_cast<double>(runs) * (length - 1);
        const double extra   = std::max(0.0, (total - perRun * runs) / joins);
        const double quiet   = std::max(0.0, (alone - perRunQ * runs) / joins);
        std::printf("ledger_draw_run_bench: run of %2d: BeginDrawRun+publish %.1f ns/run, extend+publish %.1f ns/draw (no reader %.1f), whole run %.1f ns/draw (detached %.1f)\n", length, perRun, extra, quiet, total / kDraws, detached);
        pass = pass && extra <= kGateNanoseconds;
    }
    std::printf("ledger_draw_run_bench: gate (extend+publish <= %.0f ns/draw): %s\n", kGateNanoseconds, pass && ok ? "PASS" : "FAIL");
    REQUIRE(ok);
    REQUIRE(pass);
}

namespace
{

// A lane draw whose own begin moves the serial from `serial` to serial + 2, as a ledger begin does (its seal
// check, then its record).
std::optional<DrawRunClosed> draw(DrawRunTracker& tracker, std::uint64_t& serial, std::uint32_t caller, bool threadChanged = false)
{
    const auto closed = tracker.Begin(serial, caller, threadChanged);
    serial += 2;
    tracker.Seen(serial);
    return closed;
}

} // namespace

TEST_CASE("draw_run_tally", "[ctest][completion-ledger][timeout-60]")
{
    SECTION("buckets are log2 of the length, the last open ended")
    {
        const std::pair<std::uint64_t, std::size_t> cases[] = {
            { 1, 0 },
            { 2, 1 },
            { 3, 2 },
            { 4, 2 },
            { 5, 3 },
            { 8, 3 },
            { 9, 4 },
            { 16, 4 },
            { 17, 5 },
            { 32, 5 },
            { 33, 6 },
            { 64, 6 },
            { 65, 7 },
            { 128, 7 },
            { 129, 8 },
            { 256, 8 },
            { 257, 9 },
            { 1'000'000, 9 },
        };
        for (const auto& [length, bucket] : cases)
        {
            INFO("length " << length);
            REQUIRE(DrawRunBucket(length) == bucket);
        }
        REQUIRE(kDrawRunBucketNames.size() == kDrawRunBucketCount);
        REQUIRE(kDrawRunBreakNames.size() == kDrawRunBreakCount);
    }

    SECTION("draws with no event between them extend one run")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 10;
        for (int i = 0; i < 6; ++i)
            REQUIRE(!draw(tracker, serial, kCaller));
        const auto closed = draw(tracker, serial, kCaller + 4);
        REQUIRE(closed.has_value());
        REQUIRE(closed->length == 6);
        REQUIRE(closed->reason == DrawRunBreak::Caller);
    }

    SECTION("an event that appends no record between two draws ends the run")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 0;
        draw(tracker, serial, kCaller);
        draw(tracker, serial, kCaller);
        serial += 1; // a kick or a device hand-off
        const auto closed = draw(tracker, serial, kCaller);
        REQUIRE(closed.has_value());
        REQUIRE((closed->length == 2 && closed->reason == DrawRunBreak::Record));
        // The run that began with that draw goes on.
        REQUIRE(!draw(tracker, serial, kCaller));
    }

    SECTION("another thread drawing ends the run, ahead of the other reasons")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 0;
        draw(tracker, serial, kCaller);
        draw(tracker, serial, kCaller);
        serial += 1;
        const auto closed = draw(tracker, serial, kCaller + 8, true);
        REQUIRE(closed.has_value());
        REQUIRE((closed->length == 2 && closed->reason == DrawRunBreak::Thread));
    }

    SECTION("a record another thread appends after the draw's begin ends the next draw's run")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 0;
        draw(tracker, serial, kCaller);
        // The begin captured its serial under the lock; a record that lands after it is not absorbed.
        serial += 1;
        const auto closed = draw(tracker, serial, kCaller);
        REQUIRE(closed.has_value());
        REQUIRE((closed->length == 1 && closed->reason == DrawRunBreak::Record));
    }

    SECTION("a chain draw ends the open run once")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 0;
        REQUIRE(!tracker.Chain(serial));
        draw(tracker, serial, kCaller);
        draw(tracker, serial, kCaller);
        draw(tracker, serial, kCaller);
        const auto closed = tracker.Chain(serial);
        REQUIRE(closed.has_value());
        REQUIRE((closed->length == 3 && closed->reason == DrawRunBreak::Chain));
        REQUIRE(!tracker.Chain(serial));
        // The next lane draw starts a run and closes nothing.
        serial += 2;
        REQUIRE(!draw(tracker, serial, kCaller));
    }

    SECTION("an event before a chain draw is the break, not the chain draw")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 0;
        draw(tracker, serial, kCaller);
        draw(tracker, serial, kCaller);
        serial += 1; // a fence
        const auto closed = tracker.Chain(serial);
        REQUIRE(closed.has_value());
        REQUIRE((closed->length == 2 && closed->reason == DrawRunBreak::Record));
    }

    SECTION("a begin that opened no record ends the run and is not one")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 0;
        REQUIRE(!tracker.NoRecord());
        draw(tracker, serial, kCaller);
        draw(tracker, serial, kCaller);
        const auto closed = tracker.NoRecord();
        REQUIRE(closed.has_value());
        REQUIRE((closed->length == 2 && closed->reason == DrawRunBreak::NoRecord));
        REQUIRE(!tracker.NoRecord());
        // The next draw opens a fresh run and closes nothing.
        REQUIRE(!draw(tracker, serial, kCaller));
    }

    SECTION("a report ends the open run once")
    {
        DrawRunTracker tracker;
        std::uint64_t  serial = 0;
        REQUIRE(!tracker.Flush());
        draw(tracker, serial, kCaller);
        draw(tracker, serial, kCaller);
        const auto closed = tracker.Flush();
        REQUIRE(closed.has_value());
        REQUIRE((closed->length == 2 && closed->reason == DrawRunBreak::Record));
        REQUIRE(!tracker.Flush());
    }

    SECTION("a new ledger or counter generation drops the open run uncounted")
    {
        DrawRunTracker tracker;
        int            ledgerA = 0, ledgerB = 0;
        std::uint64_t  serial = 0;
        tracker.Rebind(&ledgerA, 1);
        draw(tracker, serial, kCaller);
        tracker.Rebind(&ledgerA, 1);
        REQUIRE(tracker.Flush().has_value());
        draw(tracker, serial, kCaller);
        tracker.Rebind(&ledgerA, 2);
        REQUIRE(!tracker.Flush());
        draw(tracker, serial, kCaller);
        tracker.Rebind(&ledgerB, 2);
        REQUIRE(!tracker.Chain(serial));
        // The first draw under the new binding opens a fresh run and closes nothing.
        REQUIRE(!draw(tracker, serial, kCaller));
    }
}
