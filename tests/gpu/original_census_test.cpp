#include "gpu/guest_d3d/lean_hooks.h"
#include "gpu/guest_d3d/original_census.h"
#include "guest_import_doubles.hpp"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc/context.h>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <thread>

REX_EXTERN(sub_826A7040);
REX_EXTERN(sub_82302758);
REX_EXTERN(sub_826ABEA8);
REX_EXTERN(sub_826A9BA0);
REX_EXTERN(sub_8269C7A8);
REX_EXTERN(sub_826A9810);

REXCVAR_DECLARE(bool, native_original_census);

using namespace rerevved::gpu::guest_d3d;

TEST_CASE("original_census", "[ctest][original-census]")
{
    REXCVAR_SET(native_original_census, true);
    TakeCensusCounts();

    CountCensusEnter(CensusEntry::IndexedBuffer);
    CountCensusConsumed(CensusEntry::IndexedBuffer);
    CountCensusEnter(CensusEntry::Lowerer);
    CountCensusOriginal(CensusEntry::Lowerer, CensusCause::Off);
    CountCensusEnter(CensusEntry::TokenHandler);
    CountCensusOriginal(CensusEntry::TokenHandler, CensusCause::NoConsume);
    CountCensusEnter(CensusEntry::Present);
    CountCensusFault(CensusEntry::Present);

    const auto counts = TakeCensusCounts();
    CHECK(FormatCensusCounts(counts) ==
          " n5_enter_indexed_buffer=1 n5_consumed_indexed_buffer=1"
          " n5_enter_lowerer=1 n5_original_lowerer_off=1"
          " n5_enter_present=1 n5_fault_present=1"
          " n5_enter_token_handler=1 n5_original_token_handler_no_consume=1");

    UNSCOPED_INFO("a take clears every counter");
    CHECK(FormatCensusCounts(TakeCensusCounts()).empty());
}

TEST_CASE("lean_hooks_counter", "[ctest][original-census]")
{
    LeanCounter counter;
    SetLeanHooks(true);
    bool claimed = false, secondClaimed = true;

    std::thread first([&]
                      {
                          claimed = ClaimLeanOwner();
                          counter.Add(3);
                          counter.Add(4);
                      });
    first.join();
    std::thread second([&]
                       {
                           secondClaimed = ClaimLeanOwner();
                           counter.Add(5);
                       });
    second.join();
    SetLeanHooks(false);

    UNSCOPED_INFO("one thread claims the lean path for good, and a later thread stays shared");
    CHECK(claimed);
    CHECK(!secondClaimed);
    UNSCOPED_INFO("the owner's adds land in the owner part and the other thread's in the shared part");
    CHECK(counter.OwnerPart() == 7);
    CHECK(counter.SharedPart() == 5);
    CHECK(counter.Read() == 12);

    UNSCOPED_INFO("a drain returns the delta since the previous one");
    CHECK(counter.Drain() == 12);
    counter.Add(2);
    CHECK(counter.Drain() == 2);
    CHECK(counter.Drain() == 0);
    CHECK(counter.Read() == 14);
}

TEST_CASE("original_census_off", "[ctest][original-census]")
{
    REXCVAR_SET(native_original_census, false);
    (void)TakeCensusCounts();
    CountCensusEnter(CensusEntry::IndexedBuffer);
    CountCensusConsumed(CensusEntry::IndexedBuffer);
    CountCensusOriginal(CensusEntry::Lowerer, CensusCause::Off);
    CountCensusFault(CensusEntry::Present);
    CountCensusCaller(CensusEntry::DirectWriter, 0x8269AAAA);
    UNSCOPED_INFO("with the option off no entry, outcome or caller is counted");
    CHECK(FormatCensusCounts(TakeCensusCounts()).empty());
}

TEST_CASE("original_census_quiet", "[ctest][original-census]")
{
    REXCVAR_SET(native_original_census, true);
    using namespace std::chrono_literals;
    (void)TakeCensusCounts();
    UNSCOPED_INFO("no activity reaches the quiet");
    CHECK(WaitForCensusQuiet(10ms, 2s));

    std::atomic<bool> stop{ false };
    std::thread       producer([&]
                               {
                             while (!stop.load())
                             {
                                 CountCensusEnter(CensusEntry::Flush);
                                 CountCensusConsumed(CensusEntry::Flush);
                                 std::this_thread::sleep_for(1ms);
                             }
                               });
    const bool        busy = WaitForCensusQuiet(500ms, 800ms);
    stop.store(true);
    producer.join();
    UNSCOPED_INFO("a producer still counting keeps the quiet from being reported");
    CHECK(!busy);
    (void)TakeCensusCounts();
}

TEST_CASE("original_census_callers", "[ctest][original-census]")
{
    REXCVAR_SET(native_original_census, true);
    TakeCensusCounts();

    CountCensusCaller(CensusEntry::TilingEnd, 0x8269D3A0);
    CHECK(FormatCensusCounts(TakeCensusCounts()) == " n5_caller_tiling_end_8269d3a0=1");
    CountCensusCaller(CensusEntry::DirectWriter, 0x8269AAAA);
    CountCensusCaller(CensusEntry::DirectWriter, 0x8269AAAA);
    CountCensusCaller(CensusEntry::DirectWriter, 0);
    CountCensusCaller(CensusEntry::IndexedBuffer, 0x8269AAAA);
    const auto fields = FormatCensusCounts(TakeCensusCounts());
    UNSCOPED_INFO("a repeated LR shares a field, LR zero is other, and an untracked entry counts nothing");
    CHECK(fields == " n5_caller_direct_writer_8269aaaa=2 n5_caller_direct_writer_other=1");

    CountCensusCaller(CensusEntry::DirectWriter, 0x8269AAAA);
    UNSCOPED_INFO("a take clears the calls and keeps the slot");
    CHECK(FormatCensusCounts(TakeCensusCounts()) == " n5_caller_direct_writer_8269aaaa=1");

    for (std::uint32_t lr = 1; lr <= kCensusCallerSlots + 1; ++lr)
        CountCensusCaller(CensusEntry::Commit, lr);
    const auto  full  = TakeCensusCounts();
    const auto  index = CensusCallerIndex(CensusEntry::Commit);
    std::size_t calls = 0;
    for (const auto& slot : full.callers[index])
        calls += slot.calls;
    UNSCOPED_INFO("LRs past the slots stay counted");
    CHECK((calls == kCensusCallerSlots && full.callersOther[index] == 1));
}

TEST_CASE("original_census_tiling_bytes", "[ctest][original-census]")
{
    TakeCensusCounts();
    ResetCensusTilingBytes();

    CountCensusTilingByte(0x61);
    CountCensusTilingByte(0x61);
    CountCensusTilingByte(0x21);
    UNSCOPED_INFO("each refused value keeps a field, in order of first sight");
    CHECK(FormatCensusCounts(TakeCensusCounts()) == " n5_tiling_byte_indexed_buffer_61=2 n5_tiling_byte_indexed_buffer_21=1");

    CountCensusTilingByte(0x61);
    UNSCOPED_INFO("a take clears the counts and keeps the slots");
    CHECK(FormatCensusCounts(TakeCensusCounts()) == " n5_tiling_byte_indexed_buffer_61=1");

    // Two slots are held; six more distinct values fill the rest and the next new value is other.
    for (const std::uint8_t value : { 0x01, 0x11, 0x31, 0x41, 0x81, 0xA1, 0xFF, 0xFF, 0x61 })
        CountCensusTilingByte(value);
    const auto  full = TakeCensusCounts();
    std::size_t used = 0;
    for (const auto& slot : full.tilingBytes)
        used += slot.used;
    UNSCOPED_INFO("values past the slots stay counted as other, and a held value keeps counting");
    CHECK((used == kCensusTilingByteSlots && full.tilingBytesOther == 2));
    const auto fields = FormatCensusCounts(full);
    CHECK(fields.contains(" n5_tiling_byte_indexed_buffer_61=1"));
    CHECK(fields.contains(" n5_tiling_byte_indexed_buffer_a1=1"));
    CHECK(fields.ends_with(" n5_tiling_byte_indexed_buffer_other=2"));
}

namespace
{

std::int64_t depthOf(HookFamily family)
{
    return SnapshotHookDepths().depth[static_cast<std::size_t>(family)];
}

// Waits until `count` threads report being inside their hooks.
void waitForInside(const std::atomic<int>& inside, int count)
{
    while (inside.load() < count)
        std::this_thread::yield();
}

} // namespace

TEST_CASE("hook_depth_parked_call", "[ctest][original-census]")
{
    REXCVAR_SET(native_original_census, true);
    using namespace std::chrono_literals;
    (void)TakeCensusCounts();
    REQUIRE(SnapshotHookDepths().total == 0);

    std::atomic<bool> inside{ false };
    std::atomic<bool> release{ false };
    std::thread       parked([&]
                             {
                           const HookDepthGuard guard(HookFamily::Draw);
                           inside.store(true);
                           while (!release.load())
                               std::this_thread::sleep_for(1ms);
                             });
    while (!inside.load())
        std::this_thread::yield();

    const bool quiet = WaitForCensusQuiet(20ms, 2s);
    const auto held  = SnapshotHookDepths();
    const auto text  = FormatHookDepths(held);
    release.store(true);
    parked.join();

    UNSCOPED_INFO("the quiet wait cannot see a call parked inside a hook");
    CHECK(quiet);
    UNSCOPED_INFO("the depth counts it");
    CHECK(held.depth[static_cast<std::size_t>(HookFamily::Draw)] == 1);
    CHECK(held.total == 1);
    CHECK(text.starts_with(" n5_final_hook_depth_total=1 n5_final_hook_depth_draw=1 n5_final_hook_depth_route=0"));
    UNSCOPED_INFO("the guard counts nothing in the census");
    CHECK(FormatCensusCounts(TakeCensusCounts()).empty());
    UNSCOPED_INFO("a return brings the depth back to zero");
    CHECK(SnapshotHookDepths().total == 0);
}

TEST_CASE("hook_depth_nested", "[ctest][original-census]")
{
    REQUIRE(SnapshotHookDepths().total == 0);
    {
        const HookDepthGuard root(HookFamily::Route);
        CHECK(depthOf(HookFamily::Route) == 1);
        CHECK(SnapshotHookDepths().total == 1);
        {
            const HookDepthGuard child(HookFamily::Ring);
            const HookDepthGuard sibling(HookFamily::Route);
            CHECK(depthOf(HookFamily::Route) == 2);
            CHECK(depthOf(HookFamily::Ring) == 1);
            CHECK(depthOf(HookFamily::Draw) == 0);
            CHECK(SnapshotHookDepths().total == 3);
        }
        CHECK(depthOf(HookFamily::Route) == 1);
        CHECK(depthOf(HookFamily::Ring) == 0);
    }
    CHECK(SnapshotHookDepths().total == 0);
}

TEST_CASE("hook_depth_concurrent", "[ctest][original-census]")
{
    constexpr int threadCount = 6;
    REQUIRE(SnapshotHookDepths().total == 0);

    std::atomic<int>         inside{ 0 };
    std::atomic<bool>        release{ false };
    std::vector<std::thread> threads;
    for (int i = 0; i < threadCount; ++i)
        threads.emplace_back([&, i]
                             {
                                 for (int n = 0; n < 5000; ++n)
                                 {
                                     const HookDepthGuard outer(HookFamily::Route);
                                     const HookDepthGuard inner(i % 2 ? HookFamily::Draw : HookFamily::Ring);
                                 }
                                 const HookDepthGuard held(HookFamily::GuestApi);
                                 inside.fetch_add(1);
                                 while (!release.load())
                                     std::this_thread::yield();
                             });
    waitForInside(inside, threadCount);
    UNSCOPED_INFO("every thread parked inside holds one count of its family");
    CHECK(depthOf(HookFamily::GuestApi) == threadCount);
    CHECK(SnapshotHookDepths().total == threadCount);
    release.store(true);
    for (auto& thread : threads)
        thread.join();
    UNSCOPED_INFO("the repeated nested entries cancelled exactly");
    CHECK(SnapshotHookDepths().total == 0);
}

TEST_CASE("hook_depth_thread_exit_without_unwind", "[ctest][original-census]")
{
    REQUIRE(SnapshotHookDepths().total == 0);

    // A thread that leaves through ExitThread never runs the destructor of a guard on its stack;
    // storage that is never destroyed models that.
    alignas(HookDepthGuard) static unsigned char storage[sizeof(HookDepthGuard)];
    std::thread                                  leaver([&]
                                                        {
                           ::new (static_cast<void*>(storage)) HookDepthGuard(HookFamily::WindowWriter);
                                                        });
    leaver.join();

    const auto text = FormatHookDepths(SnapshotHookDepths());
    UNSCOPED_INFO("the count stays after the thread is gone and the final record shows it");
    CHECK(depthOf(HookFamily::WindowWriter) == 1);
    CHECK(text.starts_with(" n5_final_hook_depth_total=1 "));
    CHECK(text.contains(" n5_final_hook_depth_window_writer=1"));

    // Test cleanup of the deliberately leaked count.
    NoteHookLeave(HookFamily::WindowWriter);
    CHECK(SnapshotHookDepths().total == 0);
}

TEST_CASE("hook_depth_record_fields", "[ctest][original-census]")
{
    REXCVAR_SET(native_original_census, true);
    REQUIRE(SnapshotHookDepths().total == 0);
    UNSCOPED_INFO("the depth fields are always printed, zero included, in a fixed order");
    CHECK(FormatHookDepths(SnapshotHookDepths()) ==
          " n5_final_hook_depth_total=0 n5_final_hook_depth_draw=0 n5_final_hook_depth_route=0"
          " n5_final_hook_depth_guest_api=0 n5_final_hook_depth_ring=0 n5_final_hook_depth_present_replace=0"
          " n5_final_hook_depth_window_writer=0 n5_final_hook_depth_aux=0 n5_final_hook_depth_worker_body=0"
          " n5_final_hook_depth_stable=1");

    (void)TakeCensusCounts();
    CountCensusEnter(CensusEntry::IndexedBuffer);
    CountCensusConsumed(CensusEntry::IndexedBuffer);
    const HookDepthGuard guard(HookFamily::Draw);
    UNSCOPED_INFO("the census fields are the same with a guard held");
    CHECK(FormatCensusCounts(TakeCensusCounts()) == " n5_enter_indexed_buffer=1 n5_consumed_indexed_buffer=1");
}

TEST_CASE("hook_depth_worker_body_excluded", "[ctest][original-census]")
{
    REQUIRE(SnapshotHookDepths().total == 0);
    const HookDepthGuard worker(HookFamily::WorkerBody);
    const auto           held = SnapshotHookDepths();
    UNSCOPED_INFO("a worker thread body is shown in its own field and not in the total");
    CHECK(held.depth[static_cast<std::size_t>(HookFamily::WorkerBody)] == 1);
    CHECK(held.total == 0);
    CHECK(FormatHookDepths(held).contains(" n5_final_hook_depth_total=0 "));
    CHECK(FormatHookDepths(held).contains(" n5_final_hook_depth_worker_body=1 n5_final_hook_depth_stable=1"));
    UNSCOPED_INFO("only the routed thread entry is a worker body");
    CHECK(RouteHookFamily(0x826ABEA8) == HookFamily::WorkerBody);
    CHECK(RouteHookFamily(0x826A4150) == HookFamily::Route);
}

TEST_CASE("hook_depth_settle_scripted", "[ctest][original-census]")
{
    using Reading    = std::array<std::int64_t, kHookFamilyCount>;
    const auto draw  = static_cast<std::size_t>(HookFamily::Draw);
    const auto route = static_cast<std::size_t>(HookFamily::Route);

    // A call moves from route to draw between the two family reads, so the first pass sees neither;
    // the later passes see it move on, and no three passes agree.
    std::size_t calls  = 0;
    const auto  moving = SettleHookDepths(
        [&](Reading& into)
        {
            into = {};
            if (calls != 0)
                into[calls % 2 ? draw : route] = 1;
            ++calls;
        });
    UNSCOPED_INFO("passes that keep disagreeing are not reported as stable");
    CHECK(!moving.stable);
    UNSCOPED_INFO("the read count is bounded");
    CHECK(calls == 8);

    calls              = 0;
    const auto settled = SettleHookDepths(
        [&](Reading& into)
        {
            into = {};
            if (calls++ > 0)
                into[draw] = 1;
        });
    UNSCOPED_INFO("a torn first pass is replaced by the agreeing passes after it");
    CHECK((settled.stable && settled.total == 1 && settled.depth[draw] == 1));
    CHECK(calls == 4);

    calls            = 0;
    const auto still = SettleHookDepths(
        [&](Reading& into)
        {
            into = {};
            ++calls;
        });
    UNSCOPED_INFO("three equal passes are stable at the fewest reads");
    CHECK((still.stable && still.total == 0 && calls == 3));
}

TEST_CASE("hook_depth_flipping_threads", "[ctest][original-census]")
{
    using namespace std::chrono_literals;
    REQUIRE(SnapshotHookDepths().total == 0);

    // One family is entered before the other leaves, so a hook is always active.
    std::atomic<bool> stop{ false };
    NoteHookEnter(HookFamily::Draw);
    std::thread   flipper([&]
                          {
                            while (!stop.load(std::memory_order_relaxed))
                            {
                                NoteHookEnter(HookFamily::Route);
                                NoteHookLeave(HookFamily::Draw);
                                NoteHookEnter(HookFamily::Draw);
                                NoteHookLeave(HookFamily::Route);
                            }
                          });
    std::uint64_t zeroStable = 0, snapshots = 0;
    for (const auto end = std::chrono::steady_clock::now() + 300ms; std::chrono::steady_clock::now() < end; ++snapshots)
    {
        const auto seen = SnapshotHookDepths();
        if (seen.stable && seen.total == 0)
            ++zeroStable;
    }
    stop.store(true);
    flipper.join();
    NoteHookLeave(HookFamily::Draw);
    UNSCOPED_INFO("a snapshot never claims a stable zero while a hook is always active");
    CHECK(snapshots > 0);
    CHECK(zeroStable == 0);
    CHECK(SnapshotHookDepths().total == 0);
}

namespace
{

using HookEntry = void (*)(PPCContext&, std::uint8_t*);
using rerevved::tests::guest_imports::ScopedImport;

PPCContext hookContext()
{
    PPCContext ctx{};
    ctx.r1.u64  = 0x8000;
    ctx.r13.u64 = 0x4000;
    ctx.lr      = 0x1000;
    return ctx;
}

// The depths a real hook shows while its Original body runs.
HookDepths depthInOriginal(HookEntry hook, std::uint32_t address)
{
    std::vector<std::uint8_t> memory(0x10000);
    auto                      ctx = hookContext();
    HookDepths                inside;
    bool                      ran = false;
    ScopedImport              original(address,
                                       [&](std::uint32_t, PPCContext&, std::uint8_t*)
                                       {
                              inside = SnapshotHookDepths();
                              ran    = true;
                                       });
    hook(ctx, memory.data());
    REQUIRE(ran);
    return inside;
}

std::int64_t held(const HookDepths& depths, HookFamily family)
{
    return depths.depth[static_cast<std::size_t>(family)];
}

} // namespace

TEST_CASE("hook_depth_real_hooks", "[ctest][original-census]")
{
    REQUIRE(SnapshotHookDepths().total == 0);

    UNSCOPED_INFO("each real hook holds its family while Original runs");
    CHECK(held(depthInOriginal(sub_826A7040, 0x826A7040), HookFamily::Draw) == 1);
    CHECK(held(depthInOriginal(sub_82302758, 0x82302758), HookFamily::Route) == 1);
    CHECK(held(depthInOriginal(sub_826ABEA8, 0x826ABEA8), HookFamily::WorkerBody) == 1);
    CHECK(held(depthInOriginal(sub_826A9BA0, 0x826A9BA0), HookFamily::Ring) == 1);
    CHECK(held(depthInOriginal(sub_8269C7A8, 0x8269C7A8), HookFamily::GuestApi) == 1);
    CHECK(held(depthInOriginal(sub_826A9810, 0x826A9810), HookFamily::Aux) == 1);
    UNSCOPED_INFO("the worker body is not in the total, a route hook is");
    CHECK(depthInOriginal(sub_826ABEA8, 0x826ABEA8).total == 0);
    CHECK(depthInOriginal(sub_82302758, 0x82302758).total == 1);
    UNSCOPED_INFO("a return leaves nothing behind");
    CHECK(SnapshotHookDepths().total == 0);

    // A route hook whose Original runs a draw hook: both families are held, then both return.
    std::vector<std::uint8_t> memory(0x10000);
    auto                      ctx = hookContext();
    HookDepths                nested;
    ScopedImport              child(0x826A7040,
                                    [&](std::uint32_t, PPCContext&, std::uint8_t*)
                                    {
                           nested = SnapshotHookDepths();
                                    });
    ScopedImport              root(0x82302758,
                                   [&](std::uint32_t, PPCContext& inner, std::uint8_t* base)
                                   {
                          sub_826A7040(inner, base);
                                   });
    sub_82302758(ctx, memory.data());
    UNSCOPED_INFO("a root hook and its child hook count each family once");
    CHECK((held(nested, HookFamily::Route) == 1 && held(nested, HookFamily::Draw) == 1 && nested.total == 2));
    CHECK(SnapshotHookDepths().total == 0);
}

TEST_CASE("hook_depth_slots_isolated", "[ctest][original-census]")
{
    UNSCOPED_INFO("each family counter owns a 128-byte line, the larger of the supported line sizes");
    CHECK(alignof(HookDepthSlot) == 128);
    CHECK(sizeof(HookDepthSlot) == 128);
    CHECK(reinterpret_cast<std::uintptr_t>(&hookDepthSlots[1]) - reinterpret_cast<std::uintptr_t>(&hookDepthSlots[0]) == 128);
}
