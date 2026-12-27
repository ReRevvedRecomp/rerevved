#include "gpu/completion/completion_ledger.h"
#include "gpu/guest_d3d/native_draw_hit.h"
#include "gpu/guest_d3d/native_scene_lane.h"

#include "ledger_draw_run_doubles.h"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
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

struct Fixture
{
    NullSink                 sink;
    NullDraws                draws;
    std::mutex               mutex;
    std::vector<std::string> failures;
    CompletionLedger         ledger;

    Fixture()
    : ledger(LedgerConfig{ .mode   = NativeDrawMode::Strict,
                           .sink   = &sink,
                           .draws  = &draws,
                           .failed = [this](const LedgerFailure& failure)
                           {
                               std::lock_guard lock(mutex);
                               failures.push_back(failure.detail);
                           },
                           .reservedDrawSlot = true })
    {
        ledger.BeginRingEpoch();
        ledger.RegisterWriteback(kWriteback);
    }
};

// Draws joining runs, for the scope of a test.
struct DrawRuns
{
    explicit DrawRuns(bool on)
    {
        SetSceneLaneDrawRuns(on);
    }

    ~DrawRuns()
    {
        SetSceneLaneDrawRuns(false);
    }
};

// One lane draw on this thread: a decided hit, the lane's ledger begin, and the record the hit then names.
NativeDrawHitLedger laneDraw(Fixture& fixture, NativeDrawHook hook, std::uint32_t caller)
{
    StageNativeDrawHit();
    PublishNativeDrawHit();
    BeginLaneDrawLedger(fixture.ledger, hook, caller);
    NativeDrawHitLedger named;
    if (const auto* hit = PendingNativeDrawHit())
        named = hit->ledger;
    DiscardNativeDrawHit();
    return named;
}

CompletionLedger::DetachedDraw detachedOf(const NativeDrawHitLedger& named)
{
    return { named.span, named.index };
}

// The record a hit's handle names: a run draw's handle carries its ordinal beside the record index.
std::size_t recordIndex(const NativeDrawHitLedger& named)
{
    return named.index & 0xFFFFFFFFU;
}

std::uint64_t ordinalOf(const NativeDrawHitLedger& named)
{
    return (named.index >> 44) & 0x7FFFFU;
}

bool sameRecord(const NativeDrawHitLedger& a, const NativeDrawHitLedger& b)
{
    return a.open && b.open && a.span == b.span && recordIndex(a) == recordIndex(b);
}

} // namespace

TEST_CASE("ledger_draw_run_lane", "[ctest][completion-ledger][timeout-60]")
{
    SECTION("with the option off every lane draw takes its own record")
    {
        DrawRuns   runs(false);
        Fixture    fixture;
        const auto first  = laneDraw(fixture, kHook, kCaller);
        const auto second = laneDraw(fixture, kHook, kCaller);
        REQUIRE((first.open && second.open));
        REQUIRE(second.index == first.index + 1);
        REQUIRE((ordinalOf(first) == 0 && ordinalOf(second) == 0));
    }

    SECTION("lane draws of one hook and caller share one record")
    {
        DrawRuns   runs(true);
        Fixture    fixture;
        const auto first  = laneDraw(fixture, kHook, kCaller);
        const auto second = laneDraw(fixture, kHook, kCaller);
        const auto third  = laneDraw(fixture, kHook, kCaller);
        REQUIRE(first.open);
        REQUIRE(sameRecord(first, second));
        REQUIRE(sameRecord(first, third));
        UNSCOPED_INFO("each draw of the run names its own ordinal");
        REQUIRE((ordinalOf(first) == 0 && ordinalOf(second) == 1 && ordinalOf(third) == 2));
    }

    SECTION("a caller or a hook change opens a new run")
    {
        DrawRuns   runs(true);
        Fixture    fixture;
        const auto first  = laneDraw(fixture, kHook, kCaller);
        const auto caller = laneDraw(fixture, kHook, kCaller + 4);
        const auto hook   = laneDraw(fixture, NativeDrawHook::IndexedBuffer, kCaller + 4);
        REQUIRE(recordIndex(caller) == recordIndex(first) + 1);
        REQUIRE(recordIndex(hook) == recordIndex(caller) + 1);
    }

    SECTION("a chain draw between lane draws splits the run and keeps the record order")
    {
        DrawRuns   runs(true);
        Fixture    fixture;
        const auto first  = laneDraw(fixture, kHook, kCaller);
        const auto second = laneDraw(fixture, kHook, kCaller);
        // The chain's own draw, with no hit pending: an ordinary record.
        BeginDrawLedger(fixture.ledger, kHook, kCaller);
        REQUIRE(PendingNativeDrawHit() == nullptr);
        fixture.ledger.FinishDraw(1, kHook, kCaller, std::nullopt);
        const auto third = laneDraw(fixture, kHook, kCaller);
        REQUIRE(sameRecord(first, second));
        REQUIRE(recordIndex(third) == recordIndex(first) + 2);
    }

    SECTION("another thread's lane draw does not join this thread's run")
    {
        DrawRuns            runs(true);
        Fixture             fixture;
        const auto          first = laneDraw(fixture, kHook, kCaller);
        NativeDrawHitLedger other;
        std::thread         thread([&]
                                   {
                               other = laneDraw(fixture, kHook, kCaller);
                                   });
        thread.join();
        REQUIRE(other.open);
        REQUIRE(!sameRecord(first, other));
    }

    SECTION("a lane draw with no hit pending is the plain begin")
    {
        DrawRuns runs(true);
        Fixture  fixture;
        BeginLaneDrawLedger(fixture.ledger, kHook, kCaller);
        REQUIRE(PendingNativeDrawHit() == nullptr);
        fixture.ledger.FinishDraw(1, kHook, kCaller, std::nullopt);
        std::lock_guard lock(fixture.mutex);
        REQUIRE(fixture.failures.empty());
    }

    SECTION("a draw that unwinds after joining fails alone, as one unwound draw")
    {
        DrawRuns   runs(true);
        Fixture    fixture;
        const auto first  = laneDraw(fixture, kHook, kCaller);
        const auto second = laneDraw(fixture, kHook, kCaller);
        const auto third  = laneDraw(fixture, kHook, kCaller);
        REQUIRE((sameRecord(first, second) && sameRecord(first, third)));
        fixture.ledger.FinishDraw(detachedOf(first), 1, kHook, kCaller, std::nullopt);
        fixture.ledger.AbandonDraw(detachedOf(second));
        fixture.ledger.FinishDraw(detachedOf(third), 2, kHook, kCaller, std::nullopt);
        std::lock_guard lock(fixture.mutex);
        REQUIRE(fixture.failures == std::vector<std::string>{ "draw_abandoned" });
    }

    SECTION("a failed session gives the lane draw no record")
    {
        DrawRuns runs(true);
        Fixture  fixture;
        laneDraw(fixture, kHook, kCaller);
        fixture.ledger.Fail("fixture_failure", ProgressKind::Draw, kCaller);
        const auto after = laneDraw(fixture, kHook, kCaller);
        REQUIRE(!after.open);
    }

    SECTION("a device handoff to another thread ends the run, and that thread's draw opens its own")
    {
        DrawRuns runs(true);
        Fixture  fixture;
        fixture.ledger.AcquireDevice();
        const auto first = laneDraw(fixture, kHook, kCaller);
        // The owner releases and another thread takes the device, as a swap handoff orders their records.
        fixture.ledger.ReleaseDevice();
        NativeDrawHitLedger second;
        std::thread         thread([&]
                                   {
                               fixture.ledger.AcquireDevice();
                               second = laneDraw(fixture, kHook, kCaller);
                                   });
        thread.join();
        REQUIRE(first.open);
        REQUIRE(second.open);
        REQUIRE(!sameRecord(first, second));
        REQUIRE(ordinalOf(second) == 0);
        std::lock_guard lock(fixture.mutex);
        UNSCOPED_INFO("the handoff raised no failure");
        REQUIRE(fixture.failures.empty());
    }
}
