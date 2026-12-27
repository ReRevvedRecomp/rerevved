// native_ring_consume_publish: the wait monitor, the watchdog poll and the supplemental
// counters, over an injected clock. Entry invariants are checked next to the planners in
// ring_stubs_test.cpp, which owns a fake guest memory.

#include "gpu/diagnostics/wait_windows.h"
#include "gpu/guest_d3d/ring_stubs.h"

#include <rex/cvar.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

REXCVAR_DECLARE(bool, native_ring_consume_publish);

namespace
{

using namespace rerevved::gpu::guest_d3d;

std::atomic<std::uint64_t> fakeNow{ 5'000'000 };

std::uint64_t fakeClock() noexcept
{
    return fakeNow.load();
}

constexpr std::uint64_t kBound = 2'000'000; // the two-second debt bound, in microseconds

class Services final : public IRingStubServices
{
public:
    void Kick(std::uint32_t) override
    {
    }
};

// The monitor is live while the services are published and the cvar is on.
struct Session
{
    explicit Session(bool enabled = true)
    {
        REXCVAR_SET(native_ring_consume_publish, enabled);
        PublishRingStubServices(std::make_shared<Services>());
        SetRingConsumeClock(&fakeClock);
        fakeNow = 5'000'000;
        // A final take also clears what an earlier lifecycle change latched.
        (void)TakeRingConsumeCounts(true);
    }

    ~Session()
    {
        WithdrawRingStubServices();
        SetRingConsumeClock(nullptr);
        REXCVAR_SET(native_ring_consume_publish, false);
    }
};

const RingWaitStats& stats(const RingConsumeCounts& counts, RingWaitKind kind)
{
    return counts.wait[static_cast<std::size_t>(kind)];
}

void scopesAreInertWithoutTheCvar()
{
    Session session(false);
    {
        const RingWaitScope scope(RingWaitKind::Fence, 0x1000, 0x8269C61C, 0x13);
        fakeNow += 10 * kBound;
        UNSCOPED_INFO("off: the watchdog sees no scope");
        CHECK(PollRingWaits(kBound).empty());
    }
    const auto counts = TakeRingConsumeCounts();
    UNSCOPED_INFO("off: a scope counts nothing");
    CHECK((stats(counts, RingWaitKind::Fence).calls == 0 && stats(counts, RingWaitKind::Fence).active == 0));
    UNSCOPED_INFO("off: no field is formatted");
    CHECK(FormatRingConsumeCounts(counts).empty());
}

void scopesCountCallsDurationsAndActive()
{
    Session session;
    {
        const RingWaitScope fence(RingWaitKind::Fence, 0x1000, 0x8269C61C, 0x13);
        const auto          open = TakeRingConsumeCounts();
        UNSCOPED_INFO("an open scope is active and not yet a completed call");
        CHECK((stats(open, RingWaitKind::Fence).active == 1 && stats(open, RingWaitKind::Fence).calls == 0));
        fakeNow += 250;
    }
    {
        const RingWaitScope fence(RingWaitKind::Fence, 0x1000, 0x8269C61C, 0x15);
        fakeNow += 100;
    }
    {
        const RingWaitScope space(RingWaitKind::RingSpace, 0x1000, 0x8269B1F0);
        fakeNow += 7;
    }
    {
        const RingWaitScope drain(RingWaitKind::Drain, 0x1000, 0x8269C868);
        fakeNow += 40;
    }
    const auto  counts = TakeRingConsumeCounts();
    const auto& fence  = stats(counts, RingWaitKind::Fence);
    UNSCOPED_INFO("fence waits: calls, total and maximum microseconds");
    CHECK((fence.calls == 2 && fence.totalUs == 350 && fence.maxUs == 250 && fence.active == 0));
    UNSCOPED_INFO("ring-space waits are counted apart");
    CHECK((stats(counts, RingWaitKind::RingSpace).calls == 1 && stats(counts, RingWaitKind::RingSpace).totalUs == 7));
    UNSCOPED_INFO("drain waits are counted apart");
    CHECK((stats(counts, RingWaitKind::Drain).calls == 1 && stats(counts, RingWaitKind::Drain).maxUs == 40));
    const auto fields = FormatRingConsumeCounts(counts);
    UNSCOPED_INFO("fence fields: " + fields);
    CHECK(fields.find(" rc_wait_fence_calls=2 rc_wait_fence_total_us=350 rc_wait_fence_max_us=250 rc_wait_fence_active=0") != std::string::npos);
    UNSCOPED_INFO("ringspace and drain fields: " + fields);
    CHECK((fields.find(" rc_wait_ringspace_calls=1") != std::string::npos && fields.find(" rc_wait_drain_calls=1") != std::string::npos));
    UNSCOPED_INFO("a second take is empty");
    CHECK(FormatRingConsumeCounts(TakeRingConsumeCounts()).empty());
}

void reentryAndThreadsKeepOneCountEach()
{
    Session session;
    {
        const RingWaitScope outer(RingWaitKind::Fence, 0x1000, 0x8269C61C, 0x13);
        const RingWaitScope inner(RingWaitKind::Fence, 0x1000, 0x8269C868, 0x13);
        std::atomic<bool>   open{ false }, release{ false };
        std::thread         other(
            [&]
            {
                const RingWaitScope scope(RingWaitKind::Fence, 0x1000, 0x82303E40, 0x15);
                open = true;
                while (!release)
                    std::this_thread::yield();
            });
        while (!open)
            std::this_thread::yield();
        UNSCOPED_INFO("reentry and a second thread are three active waits");
        CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 3);
        release = true;
        other.join();
        UNSCOPED_INFO("the finished thread leaves two");
        CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 2);
        fakeNow += 5;
    }
    const auto counts = TakeRingConsumeCounts();
    UNSCOPED_INFO("the two scopes still open at the earlier takes complete one call each");
    CHECK((stats(counts, RingWaitKind::Fence).active == 0 && stats(counts, RingWaitKind::Fence).calls == 2));
}

void watchdogReportsAtTheBoundaryOnce()
{
    Session             session;
    const RingWaitScope fence(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += kBound - 1;
    UNSCOPED_INFO("one microsecond short of the bound is silent");
    CHECK(PollRingWaits(kBound).empty());
    fakeNow += 1;
    const auto reports = PollRingWaits(kBound);
    UNSCOPED_INFO("the bound itself reports");
    CHECK(reports.size() == 1);
    if (reports.size() == 1)
    {
        const auto& report = reports[0];
        UNSCOPED_INFO("the report names kind, device, caller, fence and elapsed time");
        CHECK((report.kind == RingWaitKind::Fence && report.device == 0x2000 && report.caller == 0x8269C61C && report.requested == 0x13 && report.elapsedUs == kBound));
        UNSCOPED_INFO("the report carries the thread and generation");
        CHECK((report.thread != 0 && report.generation != 0));
    }
    fakeNow += kBound;
    UNSCOPED_INFO("a scope is reported once");
    CHECK(PollRingWaits(kBound).empty());
    const auto counts = TakeRingConsumeCounts();
    UNSCOPED_INFO("rc_watchdog_fence counts the report");
    CHECK((counts.watchdogFence == 1 && counts.watchdogDrain == 0));
    UNSCOPED_INFO("the watchdog field is formatted");
    CHECK(FormatRingConsumeCounts(counts).find(" rc_watchdog_fence=1") != std::string::npos);
}

void watchdogCoversDrainsAndSkipsRingSpace()
{
    Session             session;
    const RingWaitScope drain(RingWaitKind::Drain, 0x2000, 0x8269C868);
    const RingWaitScope space(RingWaitKind::RingSpace, 0x2000, 0x8269B1F0);
    fakeNow += 3 * kBound;
    const auto reports = PollRingWaits(kBound);
    UNSCOPED_INFO("only the drain is reported; a ring-space wait has no watchdog");
    CHECK((reports.size() == 1 && reports[0].kind == RingWaitKind::Drain));
    const auto counts = TakeRingConsumeCounts();
    UNSCOPED_INFO("rc_watchdog_drain counts it");
    CHECK((counts.watchdogDrain == 1 && counts.watchdogFence == 0));
}

void watchdogStaysSilentWhenIdle()
{
    Session session;
    fakeNow += 100 * kBound;
    UNSCOPED_INFO("idle: no scope, no report");
    CHECK(PollRingWaits(kBound).empty());
    {
        const RingWaitScope fence(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
        fakeNow += kBound / 2;
    }
    fakeNow += 100 * kBound;
    UNSCOPED_INFO("a completed wait is never reported afterwards");
    CHECK(PollRingWaits(kBound).empty());
    const auto counts = TakeRingConsumeCounts();
    UNSCOPED_INFO("no watchdog count without a stalled scope");
    CHECK((counts.watchdogFence == 0 && counts.watchdogDrain == 0));
}

void lifecycleChangeResetsTheTable()
{
    Session session;
    auto    scope = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += 3 * kBound;
    // Publishing again starts a new generation: the old scope is neither reported
    // nor left counted as active.
    PublishRingStubServices(std::make_shared<Services>());
    UNSCOPED_INFO("a new generation drops the old scope from the table");
    CHECK(PollRingWaits(kBound).empty());
    UNSCOPED_INFO("the active count is reset with the generation");
    CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 0);
    scope.reset();
    const auto closed = TakeRingConsumeCounts();
    UNSCOPED_INFO("the old scope's exit completes its call and cannot underflow the active count");
    CHECK((stats(closed, RingWaitKind::Fence).active == 0 && stats(closed, RingWaitKind::Fence).calls == 1));
    {
        const RingWaitScope fresh(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x15);
        fakeNow += kBound;
        UNSCOPED_INFO("the table works again in the new generation");
        CHECK(PollRingWaits(kBound).size() == 1);
    }
    WithdrawRingStubServices();
    UNSCOPED_INFO("withdrawal stops the monitor");
    CHECK(!RingConsumePublishRequested());
    const RingWaitScope inert(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    UNSCOPED_INFO("a scope after withdrawal counts nothing");
    CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 0);
}

void cvarOffLifecycleTouchesNoMonitorState()
{
    Session session;
    auto    scope = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    REXCVAR_SET(native_ring_consume_publish, false);
    WithdrawRingStubServices();
    PublishRingStubServices(std::make_shared<Services>());
    UNSCOPED_INFO("cvar off: publishing and withdrawing leave the monitor alone");
    CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 1);
    REXCVAR_SET(native_ring_consume_publish, true);
    PublishRingStubServices(std::make_shared<Services>());
    UNSCOPED_INFO("cvar on: publishing starts a new generation");
    CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 0);
    scope.reset();
    (void)TakeRingConsumeCounts(true);
}

std::vector<std::string>* reportSink = nullptr;

void withdrawalKeepsIncompleteEvidenceForTheFinalReport()
{
    Session                     session;
    std::vector<std::string>    logged;
    RingConsumeReportOperations ok;
    reportSink = &logged;
    ok.log     = [](std::string_view fields)
    {
        reportSink->emplace_back(fields);
    };
    // A wait stranded at withdrawal: the reset forgets the table, the report does not.
    auto wait = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += 30;
    WithdrawRingStubServices();
    UNSCOPED_INFO("withdrawal clears the active count");
    CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 0);
    const auto fields = ReportRingConsume(ok);
    UNSCOPED_INFO("the final report after withdrawal still says a wait was open: " + fields);
    CHECK((fields.find(" rc_final_incomplete=1") != std::string::npos && fields.find(" rc_final_retired_wait=1") != std::string::npos && fields.find("rc_final_retired_call") == std::string::npos));
    wait.reset();
    logged.clear();
    UNSCOPED_INFO("the note is cleared by the final report");
    CHECK(ReportRingConsume(ok).find("rc_final_incomplete") == std::string::npos);

    // A disabled session keeps it the same way.
    PublishRingStubServices(std::make_shared<Services>());
    wait = std::make_unique<RingWaitScope>(RingWaitKind::Drain, 0x2000, 0x8269C868);
    DisableRingStubs("test");
    UNSCOPED_INFO("disabling keeps the incomplete evidence");
    CHECK(ReportRingConsume(ok).find(" rc_final_incomplete=1") != std::string::npos);
    wait.reset();
    (void)ReportRingConsume(ok);
}

std::vector<std::string>* retiredSink = nullptr;

RingConsumeReportOperations retiredOperations(std::vector<std::string>& lines)
{
    retiredSink = &lines;
    RingConsumeReportOperations operations;
    operations.log = [](std::string_view)
    {
    };
    operations.logRetired = [](std::string_view line)
    {
        retiredSink->emplace_back(line);
    };
    return operations;
}

// The id the line names: the Windows thread id; elsewhere the implementation prints a hash
// of the thread id, so only the label is checked.
std::string hostThreadField()
{
#ifdef _WIN32
    return "host_thread=" + std::to_string(GetCurrentThreadId()) + " ";
#else
    return "host_thread=";
#endif
}

bool has(const std::string& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

void retiredWaitIsNamedInTheFinalReport()
{
    Session                  session;
    std::vector<std::string> lines;
    const auto               operations = retiredOperations(lines);
    auto                     wait       = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += 30;
    WithdrawRingStubServices();
    const auto fields = ReportRingConsume(operations);
    UNSCOPED_INFO("the shutdown fields still carry the retired mark: " + fields);
    CHECK(has(fields, " rc_final_retired_wait=1"));
    UNSCOPED_INFO("one line beside the report names the open wait");
    REQUIRE(lines.size() == 1);
    UNSCOPED_INFO("the retired-wait line: " + lines[0]);
    CHECK((has(lines[0], "recorded=1 overflow=0") && has(lines[0], "[fence caller=0x8269c61c") && has(lines[0], "device=0x00002000") && has(lines[0], "fence=0x13 age_us=30 not_completed]") && has(lines[0], hostThreadField())));
    wait.reset();
    lines.clear();
    UNSCOPED_INFO("the records are cleared by the final take");
    (void)ReportRingConsume(operations);
    CHECK(lines.empty());
}

void retiredWaitThatEndsLaterIsReportedCompleted()
{
    Session                  session;
    std::vector<std::string> lines;
    const auto               operations = retiredOperations(lines);
    auto                     first      = std::make_unique<RingWaitScope>(RingWaitKind::Drain, 0x2000, 0x8269C868);
    fakeNow += 30;
    auto second = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x15);
    fakeNow += 10;
    WithdrawRingStubServices();
    fakeNow += 60;
    first.reset();
    (void)ReportRingConsume(operations);
    REQUIRE(lines.size() == 1);
    UNSCOPED_INFO("the retired-wait line: " + lines[0]);
    UNSCOPED_INFO("only the wait that ended after the withdrawal is completed, 60 us after it");
    CHECK((has(lines[0], "recorded=2 overflow=0") && has(lines[0], "[drain caller=0x8269c868") && has(lines[0], "age_us=40 completed_after_us=60]") && has(lines[0], "[fence caller=0x8269c61c") && has(lines[0], "fence=0x15 age_us=10 not_completed]")));
    second.reset();
}

void retiredWaitsPastTheTableAreCounted()
{
    Session                                     session;
    std::vector<std::string>                    lines;
    const auto                                  operations = retiredOperations(lines);
    std::vector<std::unique_ptr<RingWaitScope>> scopes;
    for (std::uint32_t i = 0; i < kRetiredWaitRecords + 4; ++i)
        scopes.push_back(std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13 + 2 * i));
    WithdrawRingStubServices();
    (void)ReportRingConsume(operations);
    REQUIRE(lines.size() == 1);
    UNSCOPED_INFO("the retired-wait line: " + lines[0]);
    UNSCOPED_INFO("the records are full and the rest are counted");
    CHECK((has(lines[0], "recorded=8 overflow=4") && has(lines[0], "fence=0x13 ")));
    scopes.clear();

    // More open waits than the monitor's table holds have no fields at all and still count.
    lines.clear();
    PublishRingStubServices(std::make_shared<Services>());
    for (std::uint32_t i = 0; i < 100; ++i)
        scopes.push_back(std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13));
    WithdrawRingStubServices();
    (void)ReportRingConsume(operations);
    REQUIRE(lines.size() == 1);
    UNSCOPED_INFO("the retired-wait line: " + lines[0]);
    UNSCOPED_INFO("every open wait is a record or an overflow");
    CHECK(has(lines[0], "recorded=8 overflow=92"));
    scopes.clear();
}

void noOpenWaitPrintsNoRetiredLine()
{
    Session                  session;
    std::vector<std::string> lines;
    const auto               operations = retiredOperations(lines);
    {
        const RingWaitScope done(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
        fakeNow += 5;
    }
    WithdrawRingStubServices();
    UNSCOPED_INFO("a wait that finished before the withdrawal leaves nothing to print");
    CHECK((!has(ReportRingConsume(operations), "rc_final") && lines.empty()));
    PublishRingStubServices(std::make_shared<Services>());
    {
        // A consumed call open at retirement is named by its own field, not by a wait line.
        const RingConsumeCall call;
        WithdrawRingStubServices();
    }
    const auto fields = ReportRingConsume(operations);
    UNSCOPED_INFO("an open call alone adds no retired-wait line: " + fields);
    CHECK((has(fields, " rc_final_retired_call=1") && lines.empty()));
}

void ringSpaceWaitNamesItsStartAndAWatchedWaitIsStillRecorded()
{
    Session                  session;
    std::vector<std::string> lines;
    const auto               operations = retiredOperations(lines);
    const RingWaitScope      space(RingWaitKind::RingSpace, 0x2000, 0x8269B1F0, 0x40);
    const RingWaitScope      fence(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += 3 * kBound;
    UNSCOPED_INFO("the watchdog reports the fence wait first, which sets its reported bit");
    CHECK(PollRingWaits(kBound).size() == 1);
    WithdrawRingStubServices();
    (void)ReportRingConsume(operations);
    REQUIRE(lines.size() == 1);
    UNSCOPED_INFO("the retired-wait line: " + lines[0]);
    UNSCOPED_INFO("a reported wait is still recorded, and a ring-space wait is labelled by its start");
    CHECK((has(lines[0], "recorded=2 overflow=0") && has(lines[0], "[ringspace caller=0x8269b1f0") && has(lines[0], "ring_start=0x40 ") && has(lines[0], "[fence caller=0x8269c61c") && has(lines[0], "fence=0x13 ")));
}

std::unique_ptr<RingWaitScope> hookScope;
std::thread                    hookThread;
RingConsumeCounts              hookTake;

void endTheScopeAfterTheGenerationChanged(int point)
{
    if (point == 0)
        hookThread = std::thread([]
                                 {
                                     hookScope.reset();
                                 });
}

void takeAfterTheWaitsWereRecorded(int point)
{
    if (point == 1)
        hookThread = std::thread([]
                                 {
                                     hookTake = TakeRingConsumeCounts(true);
                                 });
}

// The racing step starts inside the retirement and blocks on its lock, so the order is the
// same on every run: it can only run once the retirement is finished.
void aWaitEndingAfterTheGenerationChangeIsCompleted()
{
    Session                  session;
    std::vector<std::string> lines;
    const auto               operations = retiredOperations(lines);
    hookScope                           = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += 30;
    SetRingRetireHookForTesting(&endTheScopeAfterTheGenerationChanged);
    WithdrawRingStubServices();
    SetRingRetireHookForTesting(nullptr);
    hookThread.join();
    (void)ReportRingConsume(operations);
    REQUIRE(lines.size() == 1);
    UNSCOPED_INFO("the retired-wait line: " + lines[0]);
    UNSCOPED_INFO("a wait that ends once the generation changed is recorded and completed");
    CHECK((has(lines[0], "recorded=1 overflow=0") && has(lines[0], "age_us=30 completed_after_us=0]")));
}

void aFinalTakeWaitsForTheRecordsOfARetirement()
{
    Session session;
    auto    wait = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += 30;
    hookTake = {};
    SetRingRetireHookForTesting(&takeAfterTheWaitsWereRecorded);
    WithdrawRingStubServices();
    SetRingRetireHookForTesting(nullptr);
    hookThread.join();
    UNSCOPED_INFO("a take started mid-retirement sees the finished record");
    CHECK((hookTake.retiredWaitCount == 1 && hookTake.retiredWait[0].requested == 0x13 && hookTake.finalRetiredWait == 1));
    wait.reset();
    (void)TakeRingConsumeCounts(true);
}

void aLateEndCannotMarkAReusedRecord()
{
    Session                  session;
    std::vector<std::string> lines;
    const auto               operations = retiredOperations(lines);
    const auto               start      = fakeNow.load();
    auto                     older      = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    WithdrawRingStubServices();
    (void)ReportRingConsume(operations);
    lines.clear();
    // The same slot, start time and record index again, in a later generation.
    PublishRingStubServices(std::make_shared<Services>());
    fakeNow    = start;
    auto newer = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    WithdrawRingStubServices();
    fakeNow += 50;
    older.reset();
    (void)ReportRingConsume(operations);
    REQUIRE(lines.size() == 1);
    UNSCOPED_INFO("the retired-wait line: " + lines[0]);
    UNSCOPED_INFO("the older wait ending late does not complete the newer record");
    CHECK((has(lines[0], "recorded=1 overflow=0") && has(lines[0], "not_completed]")));
    newer.reset();
}

std::unique_ptr<RingWaitScope> newerScope;

void startAWaitAfterTheGenerationChanged(int point)
{
    if (point == 0)
        newerScope = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x3000, 0x8269C868, 0x15);
}

// A retirement clears the table and the active counts whole, as a reset does, including a
// wait that opened in the new generation while it ran.
void aRetirementClearsEveryCountAndSlot()
{
    Session             session;
    auto                older = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    const RingWaitScope drain(RingWaitKind::Drain, 0x2000, 0x8269C868);
    SetRingRetireHookForTesting(&startAWaitAfterTheGenerationChanged);
    PublishRingStubServices(std::make_shared<Services>());
    SetRingRetireHookForTesting(nullptr);
    const auto counts = TakeRingConsumeCounts();
    UNSCOPED_INFO("every active count reads zero");
    CHECK((stats(counts, RingWaitKind::Fence).active == 0 && stats(counts, RingWaitKind::Drain).active == 0 && stats(counts, RingWaitKind::RingSpace).active == 0));
    fakeNow += 3 * kBound;
    UNSCOPED_INFO("every slot is clear: the watchdog sees no wait");
    CHECK(PollRingWaits(kBound).empty());
    older.reset();
    newerScope.reset();
}

std::unique_ptr<RingWaitScope> reusedFirst, reusedSecond;
std::uint64_t                  firstStart = 0;

void reuseSlotAtTheClaim(std::size_t)
{
    // The first wait ends and a second one takes its slot at the same clock value, between
    // the watchdog's last check of the slot and its claim.
    reusedFirst.reset();
    fakeNow      = firstStart;
    reusedSecond = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x3000, 0x8269C61C, 0x15);
}

void slotReuseDuringAPollIsNotMarkedReported()
{
    Session session;
    firstStart  = fakeNow;
    reusedFirst = std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13);
    fakeNow += 3 * kBound;
    SetRingPollClaimHookForTesting(&reuseSlotAtTheClaim);
    const auto raced = PollRingWaits(kBound);
    SetRingPollClaimHookForTesting(nullptr);
    UNSCOPED_INFO("a slot reused before the claim reports nothing for the old wait");
    CHECK(raced.empty());
    UNSCOPED_INFO("and counts no watchdog for it");
    CHECK(TakeRingConsumeCounts().watchdogFence == 0);
    fakeNow          = firstStart + 3 * kBound;
    const auto later = PollRingWaits(kBound);
    UNSCOPED_INFO("the new wait in the same slot is still reported");
    CHECK((later.size() == 1 && later[0].device == 0x3000 && later[0].requested == 0x15));
    UNSCOPED_INFO("and only once");
    CHECK(PollRingWaits(kBound).empty());
    reusedSecond.reset();
}

void tableOverflowStaysCounted()
{
    Session                                     session;
    std::vector<std::unique_ptr<RingWaitScope>> scopes;
    for (int i = 0; i < 100; ++i)
        scopes.push_back(std::make_unique<RingWaitScope>(RingWaitKind::Fence, 0x2000, 0x8269C61C, 0x13));
    UNSCOPED_INFO("scopes beyond the table are still counted active");
    CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 100);
    scopes.clear();
    UNSCOPED_INFO("and complete cleanly");
    CHECK(stats(TakeRingConsumeCounts(), RingWaitKind::Fence).active == 0);
}

void finalReportKeepsIncompleteEvidence()
{
    Session                  session;
    std::vector<std::string> logged;
    // A wait still open at shutdown marks the final report incomplete.
    auto wait = std::make_unique<RingWaitScope>(RingWaitKind::Drain, 0x2000, 0x8269C868);
    fakeNow += 30;
    {
        RingConsumeReportOperations failing;
        failing.log = [](std::string_view)
        {
            throw std::runtime_error("log failed");
        };
        const auto fields = ReportRingConsume(failing);
        UNSCOPED_INFO("a failed log returns no fields");
        CHECK(fields.empty());
    }
    wait.reset();
    RingConsumeReportOperations      ok;
    static std::vector<std::string>* sink = nullptr;
    sink                                  = &logged;
    ok.log                                = [](std::string_view fields)
    {
        sink->emplace_back(fields);
    };
    const auto fields = ReportRingConsume(ok);
    UNSCOPED_INFO("the retry logs once");
    CHECK((logged.size() == 1 && logged[0] == fields));
    UNSCOPED_INFO("the retained evidence still says a wait was open: " + fields);
    CHECK(fields.find(" rc_final_incomplete=1") != std::string::npos);
    UNSCOPED_INFO("the retry carries the counts the failed log kept: " + fields);
    CHECK(fields.find(" rc_wait_drain_calls=1") != std::string::npos);
    // A consumed call still running at shutdown is incomplete too.
    {
        const RingConsumeCall call;
        logged.clear();
        const auto open = ReportRingConsume(ok);
        UNSCOPED_INFO("a consumed call still running is incomplete: " + open);
        CHECK((open.find(" rc_final_incomplete=1") != std::string::npos && open.find(" rc_final_active_call=1") != std::string::npos));
        RetireRingConsumeMonitor();
    }
    logged.clear();
    const auto retired = ReportRingConsume(ok);
    UNSCOPED_INFO("a consumed call open at retirement is named apart from a wait: " + retired);
    CHECK((retired.find(" rc_final_retired_call=1") != std::string::npos && retired.find("rc_final_retired_wait") == std::string::npos));
    logged.clear();
    UNSCOPED_INFO("a clean shutdown reports no field");
    CHECK(ReportRingConsume(ok).empty());
}

void faultsAndSupplementalCounts()
{
    Session session;
    CountRingConsumeFault("publish_tail_store");
    CountRingConsumeFault("publish_tail_store");
    CountRingConsumeCpuFence();
    CountRingConsumeRecording();
    CountRingConsumeRecording();
    NoteRingInvariant(RingInvariant::FenceParity, 0x2000, 0x12);
    NoteRingInvariant(RingInvariant::ListCapacity, 0x2000, 0x40, 0x38);
    const auto counts = TakeRingConsumeCounts();
    UNSCOPED_INFO("supplemental counters");
    CHECK((counts.fault == 2 && counts.publishOriginalCpuFence == 1 && counts.recordingOriginal == 2));
    const auto fields = FormatRingConsumeCounts(counts);
    UNSCOPED_INFO("fields in order: " + fields);
    CHECK(fields == " rc_fault=2 rc_publish_original_cpu_fence=1 rc_recording_original=2 rc_invariant_fence_parity=1 rc_invariant_list_capacity=1");
    RingConsumeCounts a, b;
    a.fault           = 1;
    a.wait[0].maxUs   = 5;
    b.fault           = 2;
    b.wait[0].maxUs   = 9;
    b.finalIncomplete = 1;
    MergeRingConsumeCounts(a, b);
    UNSCOPED_INFO("merging sums counters and keeps the maximum and the incomplete mark");
    CHECK((a.fault == 3 && a.wait[0].maxUs == 9 && a.finalIncomplete == 1));
}

// Guest memory with one mapped allocation holding the command buffer and a device whose
// fence and pending words are readable.
class BoundsMemory final : public IRingStubMemory
{
public:
    static constexpr std::uint32_t kDevice = 0x1000, kBase = 0x40000, kSize = 0x1000;
    static constexpr std::uint32_t kHard = kBase + 0x800;

    BoundsMemory()
    {
        words_[kDevice + ring_layout::kHardLimit]     = kHard;
        words_[kDevice + ring_layout::kNextFence]     = 0x11;
        words_[kDevice + ring_layout::kWorkerPending] = 0;
    }

    std::optional<std::uint32_t> Read32(std::uint32_t address) override
    {
        const auto it = words_.find(address);
        return it == words_.end() ? std::nullopt : std::optional<std::uint32_t>(it->second);
    }

    std::optional<std::uint8_t> Read8(std::uint32_t) override
    {
        return std::nullopt;
    }

    bool Write32(std::uint32_t, std::uint32_t) override
    {
        return false;
    }

    bool Write8(std::uint32_t, std::uint8_t) override
    {
        return false;
    }

    std::optional<std::uint64_t> Exchange64(std::uint32_t, std::uint64_t) override
    {
        return std::nullopt;
    }

    std::optional<std::uint32_t> Physical(std::uint32_t address) override
    {
        return mapped(address) ? std::optional<std::uint32_t>(address) : std::nullopt;
    }

    std::optional<RingAllocation> Allocation(std::uint32_t address) override
    {
        return mapped(address) ? std::optional<RingAllocation>(RingAllocation{ kBase, kSize }) : std::nullopt;
    }

private:
    static bool mapped(std::uint32_t address)
    {
        return address >= kBase && address - kBase < kSize;
    }

    std::map<std::uint32_t, std::uint32_t> words_;
};

// Publish plan for a cursor C: R = C + 4, S below it.
PublishConsumePlan planAt(std::uint32_t cursor, std::uint32_t start, PublishBranch branch = PublishBranch::Submit)
{
    PublishConsumePlan plan;
    plan.branch = branch;
    plan.cursor = cursor;
    plan.start  = start;
    plan.next   = std::uint64_t{ cursor } + 4;
    return plan;
}

std::uint64_t extentViolations()
{
    const auto counts = TakeRingConsumeCounts();
    return counts.invariant[static_cast<std::size_t>(RingInvariant::CursorExtent)];
}

// The reservation helper 0x8269C7A8 admits C + 4 * words == G+0x34, so Publish may run with
// C equal to the hard limit; only a cursor past it is a state the guest cannot produce.
void cursorMayEqualTheHardLimit()
{
    BoundsMemory   memory;
    constexpr auto hard = BoundsMemory::kHard;
    (void)TakeRingConsumeCounts();
    UNSCOPED_INFO("a cursor below the limit is legal");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, planAt(hard - 8, hard - 0x40)) == 0 && extentViolations() == 0));
    UNSCOPED_INFO("a cursor one dword below the limit is legal");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, planAt(hard - 4, hard - 0x40)) == 0 && extentViolations() == 0));
    UNSCOPED_INFO("a cursor at the limit is legal");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, planAt(hard, hard - 0x40)) == 0 && extentViolations() == 0));
    UNSCOPED_INFO("a cursor one dword past the limit is one violation");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, planAt(hard + 4, hard - 0x40)) == 1 && extentViolations() == 1));
    UNSCOPED_INFO("a cursor far past the limit is one violation");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, planAt(hard + 0x100, hard - 0x40)) == 1 && extentViolations() == 1));
    UNSCOPED_INFO("a cursor outside the allocation is still a violation");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, planAt(BoundsMemory::kBase - 4, BoundsMemory::kBase)) >= 1 && extentViolations() == 1));

    // The limit is judged on the plan's end: with C below the limit but R past it by two
    // dwords the plan is flagged, and a C past the limit whose R is only at it is not.
    auto apart = planAt(hard - 8, hard - 0x40);
    apart.next = std::uint64_t{ hard } + 8;
    UNSCOPED_INFO("a plan end two dwords past the limit is a violation whatever the cursor field says");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, apart) == 1 && extentViolations() == 1));
    apart      = planAt(hard + 4, hard - 0x40);
    apart.next = std::uint64_t{ hard } + 4;
    UNSCOPED_INFO("a plan end at the limit plus one dword is judged as a cursor at the limit");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, apart) == 0 && extentViolations() == 0));

    // The 65-word tiled record the retained run logged: C at the limit, C - S == 0x100.
    auto tiled      = planAt(hard, hard - 0x100, PublishBranch::Tiling);
    tiled.count     = 65;
    tiled.listEnd   = 0x50000;
    tiled.listLimit = 0x50100;
    UNSCOPED_INFO("the 65-word tiled record at the limit counts nothing");
    CHECK((tiled.count == static_cast<std::int32_t>((tiled.next - tiled.start) >> 2) && CheckPublishEntry(memory, BoundsMemory::kDevice, tiled) == 0 && TakeRingConsumeCounts().invariant == std::array<std::uint64_t, kRingInvariants>{}));
    tiled           = planAt(hard + 4, hard - 0x100, PublishBranch::Tiling);
    tiled.count     = 66;
    tiled.listEnd   = 0x50000;
    tiled.listLimit = 0x50100;
    UNSCOPED_INFO("the same record one dword past the limit is a violation");
    CHECK((CheckPublishEntry(memory, BoundsMemory::kDevice, tiled) == 1 && extentViolations() == 1));
}

void waitWindowsNeverOverwriteAnOpenWindow()
{
    using rerevved::gpu::diagnostics::WaitWindows;
    WaitWindows                                  windows;
    std::array<std::size_t, WaitWindows::kSlots> open{};
    UNSCOPED_INFO("nothing overlaps while no wait was recorded");
    CHECK(windows.Overlap(1, 1'000'000) == 0);
    for (auto& slot : open)
        slot = windows.Begin(1000);
    UNSCOPED_INFO("every open window counts");
    CHECK(windows.Overlap(1000, 2000) == 8 * 1000);
    UNSCOPED_INFO("a ninth wait is dropped and counted, not written over an open one");
    CHECK(windows.Begin(1500) == WaitWindows::kNone);
    CHECK(windows.TakeDrops() == 1);
    CHECK(windows.TakeDrops() == 0);
    windows.End(WaitWindows::kNone, 3000, 100);
    windows.End(open[3], 1600, 100);
    UNSCOPED_INFO("a closed window keeps its span while others stay open");
    CHECK(windows.Overlap(1000, 2000) == 7 * 1000 + 600);
    const auto reused = windows.Begin(2000);
    UNSCOPED_INFO("the closed slot is the one reused");
    CHECK(reused == open[3]);
    windows.End(reused, 2050, 100);
    UNSCOPED_INFO("a wait under the keep threshold leaves no window");
    CHECK(windows.Overlap(2000, 2050) == 7 * 50);
    for (std::size_t i = 0; i < open.size(); ++i)
        if (i != 3)
            windows.End(open[i], 5000, 100);
    UNSCOPED_INFO("with none open, a span after the last end is answered as zero");
    CHECK((windows.Overlap(1000, 3000) == 7 * 2000 && windows.Overlap(6000, 9000) == 0));
}

#if REREVVED_DEVELOPER
void fenceWaitCountersSplitCallersBandsAndTargets()
{
    Session session(false);
    (void)TakeFenceWaitCounts();
    constexpr std::uint64_t kPresent = 0x826A4B9C, kSegment = 0x8269C3CC;
    for (const auto duration : { 500, 2000, 5000 })
    {
        const RingWaitScope scope(RingWaitKind::Fence, 0x1000, kPresent, 0x13);
        fakeNow += duration;
    }
    {
        const RingWaitScope scope(RingWaitKind::Fence, 0x1000, kSegment, 0x13);
        fakeNow += 300;
        UNSCOPED_INFO("an open wait is visible to the ledger");
        CHECK(FenceWaitOpen());
    }
    UNSCOPED_INFO("a closed wait is not");
    CHECK(!FenceWaitOpen());
    CountFenceWaitTarget(0);
    CountFenceWaitTarget(3);
    CountFenceWaitTarget(1);
    const auto counts = TakeFenceWaitCounts();
    UNSCOPED_INFO("calls and microseconds by call site, and the duration bands");
    CHECK((counts.calls[static_cast<std::size_t>(FenceWaitCaller::Present)] == 3 && counts.totalUs[static_cast<std::size_t>(FenceWaitCaller::Present)] == 7500));
    CHECK((counts.calls[static_cast<std::size_t>(FenceWaitCaller::Segment)] == 1 && counts.totalUs[static_cast<std::size_t>(FenceWaitCaller::Segment)] == 300));
    CHECK((counts.bands[0] == 2 && counts.bands[1] == 1 && counts.bands[2] == 1));
    UNSCOPED_INFO("the newest and older targets, with how far behind");
    CHECK((counts.newest == 1 && counts.older == 2 && counts.behind == 4 && counts.behindMax == 3));
    const auto fields = FormatFenceWaitCounts(counts);
    UNSCOPED_INFO("fence wait fields: " + fields);
    CHECK(fields.find(" fence_wait_present_calls=3 fence_wait_present_ms=7.5") != std::string::npos);
    CHECK(fields.find(" fence_wait_lt1ms=2 fence_wait_1to4ms=1 fence_wait_ge4ms=1") != std::string::npos);
    CHECK(fields.find(" fence_wait_newest=1 fence_wait_older=2 fence_wait_behind=4 fence_wait_behind_max=3") != std::string::npos);
    UNSCOPED_INFO("a second take is empty");
    CHECK(FormatFenceWaitCounts(TakeFenceWaitCounts()).empty());
}

void fenceSpanLegsAndBlocksAreSummed()
{
    (void)TakeFenceWaitCounts();
    FenceSpanLegs legs;
    legs.draws                                                 = true;
    legs.stamped                                               = true;
    legs.total                                                 = 6'000'000;
    legs.pollBracket                                           = 900'000;
    legs.legs[static_cast<std::size_t>(FenceLeg::FlushRecord)] = 2'000'000;
    legs.legs[static_cast<std::size_t>(FenceLeg::RecordReach)] = 4'000'000;
    CountFenceSpan(legs);
    legs.draws = false;
    CountFenceSpan(legs);
    CountFenceBlock(FenceBlock::Host, false, true);
    CountFenceBlock(FenceBlock::Host, false, false);
    CountFenceBlock(FenceBlock::ApplyCallback, true, true);
    CountFenceSleep(FenceBlock::Host, false, 1'500'000);
    CountFenceSleep(FenceBlock::Host, false, 0);
    CountFencePumpBusy(300'000);
    const auto counts = TakeFenceWaitCounts();
    UNSCOPED_INFO("spans, spans without draws and the summed legs");
    CHECK((counts.spans == 2 && counts.spansWithoutDraws == 1 && counts.spansUnstamped == 0 && counts.spanTotalNs == 12'000'000));
    UNSCOPED_INFO("passes count only while a wait is open, split by owner");
    CHECK((counts.blockPasses[0][static_cast<std::size_t>(FenceBlock::Host)] == 1 && counts.blockPasses[1][static_cast<std::size_t>(FenceBlock::ApplyCallback)] == 1));
    CHECK(counts.blockNs[0][static_cast<std::size_t>(FenceBlock::Host)] == 1'500'000);
    const auto fields = FormatFenceWaitCounts(counts);
    UNSCOPED_INFO("fence span fields: " + fields);
    CHECK(fields.find(" fence_span_count=2 fence_span_nodraws=1 fence_span_unstamped=0 fence_span_total_ms=12.0 fence_span_poll_bracket_ms=1.8") != std::string::npos);
    CHECK(fields.find(" fence_span_flush_record_ms=4.0 fence_span_record_reach_ms=8.0") != std::string::npos);
    CHECK(fields.find(" fence_block_own_host=1 fence_block_own_host_ms=1.5") != std::string::npos);
    CHECK(fields.find(" fence_block_earlier_apply_callback=1 fence_block_earlier_apply_callback_ms=0.0") != std::string::npos);
    CHECK(fields.find(" fence_pump_busy_ms=0.3") != std::string::npos);
}
#endif

} // namespace

TEST_CASE("ring_consume_monitor", "[ctest][ring-consume-monitor][timeout-60]")
{
    scopesAreInertWithoutTheCvar();
    scopesCountCallsDurationsAndActive();
    reentryAndThreadsKeepOneCountEach();
    watchdogReportsAtTheBoundaryOnce();
    watchdogCoversDrainsAndSkipsRingSpace();
    watchdogStaysSilentWhenIdle();
    lifecycleChangeResetsTheTable();
    cvarOffLifecycleTouchesNoMonitorState();
    withdrawalKeepsIncompleteEvidenceForTheFinalReport();
    retiredWaitIsNamedInTheFinalReport();
    retiredWaitThatEndsLaterIsReportedCompleted();
    retiredWaitsPastTheTableAreCounted();
    noOpenWaitPrintsNoRetiredLine();
    ringSpaceWaitNamesItsStartAndAWatchedWaitIsStillRecorded();
    aWaitEndingAfterTheGenerationChangeIsCompleted();
    aFinalTakeWaitsForTheRecordsOfARetirement();
    aLateEndCannotMarkAReusedRecord();
    aRetirementClearsEveryCountAndSlot();
    cursorMayEqualTheHardLimit();
    slotReuseDuringAPollIsNotMarkedReported();
    tableOverflowStaysCounted();
    finalReportKeepsIncompleteEvidence();
    faultsAndSupplementalCounts();
    waitWindowsNeverOverwriteAnOpenWindow();
#if REREVVED_DEVELOPER
    fenceWaitCountersSplitCallersBandsAndTargets();
    fenceSpanLegsAndBlocksAreSummed();
#endif
}
