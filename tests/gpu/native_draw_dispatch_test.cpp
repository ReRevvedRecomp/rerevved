#include "callback_checks.hpp"
#include "developer_checks.hpp"
#include "gpu/completion/completion_ledger.h"
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_texture_upload.h"
#include "gpu/guest_d3d/drain_census.h"
#if REREVVED_DEVELOPER
#include "gpu/guest_d3d/frame_capture.h"
#endif
#include "gpu/guest_d3d/guest_page_proofs.h"
#include "gpu/guest_d3d/indexed_buffer_consume.h"
#include "gpu/guest_d3d/lowerer_consume.h"
#include "gpu/guest_d3d/native_draw_dispatch.h"
#include "gpu/guest_d3d/native_draw_hit.h"
#include "gpu/guest_d3d/native_draw_profile.h"
#include "gpu/guest_d3d/native_scene_lane.h"
#include "gpu/guest_d3d/original_census.h"
#include "gpu/guest_d3d/resolve_surface_hooks.h"
#include "gpu/guest_d3d/resource_mirror_hooks.h"
#include "gpu/guest_d3d/resource_mirror_registry.h"
#include "gpu/guest_d3d/ring_stubs.h"
#include "gpu/guest_d3d/scene_draw_adapter.h"
#include "gpu/guest_d3d/scene_input_epoch.h"
#include "gpu/guest_d3d/shadow_reads.h"
#include "gpu/guest_d3d/user_pointer_consume.h"
#include "guest_import_doubles.hpp"

#if REREVVED_DEVELOPER
#include "directory_removal.hpp"
#include "gpu/diagnostics/label_draw_capture.h"
#include "gpu/diagnostics/route_trace.h"
#include "gpu/diagnostics/scene_resource_capture.h"
#include "gpu/diagnostics/shader_harvest.h"
#include "gpu/guest_d3d/draw_effect_probe.h"
#include "production_observers.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <semaphore>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/cvar.h>
#include <rex/hook.h>

REXCVAR_DECLARE(bool, native_consume_indexed_buffer);
REXCVAR_DECLARE(bool, native_consume_indexed_buffer_tiled);
REXCVAR_DECLARE(bool, native_consume_indexed_buffer_dirty);
REXCVAR_DECLARE(bool, native_consume_user_pointer);
REXCVAR_DECLARE(bool, native_consume_user_pointer_tiled);
REXCVAR_DECLARE(bool, native_consume_user_pointer_dirty);
REXCVAR_DECLARE(bool, native_consume_dirty_vertex_fetch);
REXCVAR_DECLARE(bool, native_consume_indexed_buffer_fetch_miss);
REXCVAR_DECLARE(bool, native_consume_indexed_buffer_tiled_prepass);
REXCVAR_DECLARE(bool, native_consume_lowerer);
REXCVAR_DECLARE(bool, native_consume_lowerer_tiled);
DEV_CVAR_DECLARE(bool, native_lowerer_exit_check);
DEV_CVAR_DECLARE(bool, native_original_census);

#define ORIGINAL_New(address) REX_EXTERN(sub_##address);
#if REREVVED_HOOK_LEAF_SETTERS
#define ORIGINAL_Leaf(address) REX_EXTERN(sub_##address);
#else
#define ORIGINAL_Leaf(address)
#endif
#define ORIGINAL_Existing(address)
#define ROUTE_ENTRY(address, groups, mode) ORIGINAL_##mode(address)
#include "allocation_harness.hpp"
#include "gpu/guest_d3d/route_entries.inc"
#include "manual_cases.hpp"
#undef ROUTE_ENTRY
#undef ORIGINAL_Leaf
#undef ORIGINAL_Existing
#undef ORIGINAL_New

REX_EXTERN(sub_826A3568);
REX_EXTERN(sub_826A3000);
REX_EXTERN(sub_826A39F8);
REX_EXTERN(sub_826A2FF0);
REX_EXTERN(sub_826AD150);
REX_EXTERN(sub_8268CE90);

namespace rerevved::gpu::guest_d3d
{

// Defined by native_draw_dispatch.cpp for this test only.
void SetNativeDrawHelperCreateFailForTest(bool fail) noexcept;
void SetNativeDrawWorkerCreateFailForTest(bool fail) noexcept;
void SetNativeDrawHelpIndexStartForTest(std::uint64_t start) noexcept;

} // namespace rerevved::gpu::guest_d3d

using namespace rerevved::gpu::guest_d3d;
using namespace std::chrono_literals;

// The label adapter capture stays disabled unless a case claims it. A claimed
// adapter is a non-null token that owns nothing and is never dereferenced.
namespace
{

#if REREVVED_DEVELOPER
std::atomic<bool> claimLabelAdapter{ false };
char              adapterToken = 0;

template <class Capture>
std::shared_ptr<Capture> claimedAdapter()
{
    return std::shared_ptr<Capture>(std::shared_ptr<void>(), reinterpret_cast<Capture*>(&adapterToken));
}
#endif

constexpr std::size_t   kGuestBytes = 0x8000;
constexpr std::uint32_t kGraphics   = 0x1000;
constexpr std::uint32_t kStack      = 0x7000;
// The thread's stack: the KPCR at r13 holds the base at +0x70 and the limit at +0x74.
constexpr std::uint32_t kPcr       = 0x7A00;
constexpr std::uint32_t kLowerFail = 0x8007000E;

#if REREVVED_DEVELOPER
// One entry's tally after a single call: balanced, and `cause` the only Original cause when given.
bool censusOnce(const CensusCounts& counts, CensusEntry entry, bool consumed, std::optional<CensusCause> cause)
{
    const auto    e         = static_cast<std::size_t>(entry);
    std::uint64_t originals = 0;
    for (std::size_t i = 0; i < kCensusCauseCount; ++i)
        originals += counts.original[e][i];
    const bool causeHolds = !cause || counts.original[e][static_cast<std::size_t>(*cause)] == 1;
    return counts.enter[e] == 1 && counts.enter[e] == counts.consumed[e] + counts.fault[e] + originals && counts.consumed[e] == (consumed ? 1U : 0U) && counts.fault[e] == 0 &&
           originals == (consumed ? 0U : 1U) && causeHolds;
}

// The tiling-byte census of one take: every refused value in total, and the count held for one value
// (a value past the eight slots counts only in the total).
std::uint64_t tilingByteTotal(const CensusCounts& counts)
{
    auto total = counts.tilingBytesOther;
    for (const auto& slot : counts.tilingBytes)
        total += slot.calls;
    return total;
}

std::uint64_t tilingByteHeld(const CensusCounts& counts, std::uint8_t value)
{
    for (const auto& slot : counts.tilingBytes)
        if (slot.used && slot.value == value)
            return slot.calls;
    return 0;
}
#endif

// Consume tests save and restore all six cvars; dirty vertex fetch starts off.
struct DrawConsumeCvars
{
    explicit DrawConsumeCvars(bool value = false)
    : saved{ REXCVAR_GET(native_consume_indexed_buffer),
             REXCVAR_GET(native_consume_indexed_buffer_tiled),
             REXCVAR_GET(native_consume_indexed_buffer_dirty),
             REXCVAR_GET(native_consume_user_pointer),
             REXCVAR_GET(native_consume_user_pointer_tiled),
             REXCVAR_GET(native_consume_user_pointer_dirty) }
    {
        set(value);
        REXCVAR_SET(native_consume_dirty_vertex_fetch, false);
        REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, false);
        REXCVAR_SET(native_consume_indexed_buffer_tiled_prepass, false);
    }

    ~DrawConsumeCvars()
    {
        REXCVAR_SET(native_consume_indexed_buffer, saved[0]);
        REXCVAR_SET(native_consume_indexed_buffer_tiled, saved[1]);
        REXCVAR_SET(native_consume_indexed_buffer_dirty, saved[2]);
        REXCVAR_SET(native_consume_user_pointer, saved[3]);
        REXCVAR_SET(native_consume_user_pointer_tiled, saved[4]);
        REXCVAR_SET(native_consume_user_pointer_dirty, saved[5]);
        REXCVAR_SET(native_consume_dirty_vertex_fetch, savedVertexFetch);
        REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, savedFetchMiss);
        REXCVAR_SET(native_consume_indexed_buffer_tiled_prepass, savedTiledPrepass);
    }

    static void set(bool value)
    {
        REXCVAR_SET(native_consume_indexed_buffer, value);
        REXCVAR_SET(native_consume_indexed_buffer_tiled, value);
        REXCVAR_SET(native_consume_indexed_buffer_dirty, value);
        REXCVAR_SET(native_consume_user_pointer, value);
        REXCVAR_SET(native_consume_user_pointer_tiled, value);
        REXCVAR_SET(native_consume_user_pointer_dirty, value);
    }

    std::array<bool, 6> saved;
    bool                savedVertexFetch  = REXCVAR_GET(native_consume_dirty_vertex_fetch);
    bool                savedFetchMiss    = REXCVAR_GET(native_consume_indexed_buffer_fetch_miss);
    bool                savedTiledPrepass = REXCVAR_GET(native_consume_indexed_buffer_tiled_prepass);
};

// Fixture Original behavior. Outer stubs call the hooked child symbol on a
// deeper stack frame, as generated guest code does, so nesting runs through
// the real wrappers. The capture shows 0xB0 and 0x80 byte outer frames.
std::atomic<bool>                         lowererFails{ false }, sinkFails{ false }, originalThrows{ false };
std::atomic<std::uint64_t>                originalCalls{ 0 };
thread_local int                          outerChildren     = 1;
thread_local bool                         boundNests        = false;
thread_local std::uint32_t                replayChildCaller = 0; // nonzero: the captured child LR
thread_local std::barrier<>*              childBarrier      = nullptr;
std::atomic<std::uint64_t>                bufferOriginals{ 0 }; // Original runs of 0x826A39F8
std::array<std::atomic<std::uint64_t>, 2> wrapperOriginals{};   // Original runs of 0x826A3568 and 0x826A3000
thread_local bool                         nestBuffer   = false; // the IndexedUp fixture calls 0x826A39F8 instead of its lowerer
thread_local int                          nestUp       = 0;     // the 0x826A39F8 fixture calls 0x826A3568 (1) or 0x826A3000 (2)
std::latch*                               outerEntered = nullptr;
std::latch*                               outerRelease = nullptr;

std::uint32_t load(const std::uint8_t* base, std::uint32_t address)
{
    return std::uint32_t(base[address]) << 24 | std::uint32_t(base[address + 1]) << 16 |
           std::uint32_t(base[address + 2]) << 8 | base[address + 3];
}

void store(std::uint8_t* base, std::uint32_t address, std::uint32_t value)
{
    base[address]     = std::uint8_t(value >> 24);
    base[address + 1] = std::uint8_t(value >> 16);
    base[address + 2] = std::uint8_t(value >> 8);
    base[address + 3] = std::uint8_t(value);
}

// Every guest word the dispatcher and the consumes read or write through the fixture.
std::atomic<std::uint64_t> fixtureReads{ 0 };
std::atomic<std::uint64_t> fixtureWrites{ 0 };

// A test's choice of the thread's stack limit for the next root; by default it is 0x400 below r1.
thread_local std::optional<std::uint32_t> stackLimit;

// A test's choice of r13 for the next root (the KPCR the stack bounds are read from); by default the fixture's KPCR.
thread_local std::optional<std::uint32_t> pcrRegister;

// The KPCR words of a thread whose r1 is `r1`: the base is above r1, the limit the test's or r1 - 0x400.
void placeStack(std::uint8_t* memory, std::uint32_t r1)
{
    store(memory, kPcr + 0x70, r1 + 0x100);
    store(memory, kPcr + 0x74, stackLimit.value_or(r1 > 0x400 ? r1 - 0x400 : 1));
}

// The title's vertex fetch patch tables 0x82091394 and 0x820913A8 live outside the fixture's 32 KiB; their 128 bytes read from here.
// Only the fetch miss block of testConsumeIndexedBuffer turns the remap on; every other fixture read is as before.
constexpr std::uint32_t kTableImage = 0x82091380, kTableImageBytes = 0x80, kTableFixture = 0x7D00;
bool                    remapTables = false;

bool readFixture(const std::uint8_t* base, std::uint32_t address, std::uint32_t& value)
{
    fixtureReads.fetch_add(1, std::memory_order_relaxed);
    if (remapTables && address >= kTableImage && address - kTableImage <= kTableImageBytes - 4)
        address = kTableFixture + (address - kTableImage);
    if (!base || address > kGuestBytes - 4)
        return false;
    value = load(base, address);
    return true;
}

// A test's choice of one word the writer refuses even though writableFixture accepts it.
thread_local std::optional<std::uint32_t> failWriteAt;

bool writeFixture(const std::uint8_t* base, std::uint32_t address, std::uint32_t value)
{
    fixtureWrites.fetch_add(1, std::memory_order_relaxed);
    if (!base || address > kGuestBytes - 4 || (failWriteAt && address == *failWriteAt))
        return false;
    store(const_cast<std::uint8_t*>(base), address, value);
    return true;
}

bool writableFixture(const std::uint8_t* base, std::uint32_t address, std::uint32_t bytes)
{
    return base && address >= 0x100 && std::uint64_t{ address } + bytes <= kGuestBytes;
}

// Dirty groups, pending cursor, allocation outputs and accounting beyond the 0x3500 shadow.
void lowerer(PPCContext& ctx, std::uint8_t* base)
{
    if (childBarrier)
        childBarrier->arrive_and_wait();
    if (originalThrows)
        throw std::runtime_error("fixture Original unwind");
    const auto g = ctx.r3.u32;
    store(base, g + 0x3A54, load(base, g + 0x3A54) + 1);
    if (lowererFails)
    {
        store(base, g + 0x30, 0x5000);
        ctx.r3.u64 = kLowerFail;
        return;
    }
    store(base, g + 0x18, load(base, g + 0x18) | 1);
    store(base, g + 0x3484, 0x5100);
    store(base, g + 0x3488, 0x6000);
    store(base, g + 0x348C, 0x6800);
    store(base, g + 0x3490, ctx.r6.u32 * ctx.r9.u32 / 4);
    store(base, g + 0x3494, (ctx.r7.u32 + 1) / 2);
    // Through the vertex out slot at [r1+84] and the index out slot r10.
    if (const auto slot = load(base, ctx.r1.u32 + 84))
        store(base, slot, 0x6000);
    store(base, ctx.r10.u32, 0x6800);
    ctx.r3.u64 = 0;
}

std::atomic<bool> exactLowerer{ false }, lowererDeviates{ false };

// The fixture Original cannot take a path it does not emulate; a test that reaches one is wrong.
[[noreturn]] void fixtureStops(const char* message)
{
    throw std::logic_error(std::string("fixture Original: ") + message);
}

// Fixed pool 0x826A6848: g100:13237-13311.
std::uint32_t exactFixedTake(std::uint8_t* base, std::uint32_t g, std::uint32_t size, std::uint32_t align)
{
    const auto pool = load(base, g + 0x34CC);
    auto       top  = load(base, g + 0x3A44);
    if (!top)
        top = (load(base, pool + 156) & 0xFFFFFFFC) + load(base, pool + 152);
    const auto buffer = (top - (size & 0xFFFFFFFC)) & ~(align - 1);
    if (buffer < load(base, g + 0x30) + 164)
        return 0;
    const auto delta = (top - buffer) & 0xFFFFFFFC;
    store(base, g + 0x3A44, buffer);
    store(base, g + 0x34, load(base, g + 0x34) - delta);
    store(base, g + 0x38, load(base, g + 0x38) - delta);
    return buffer;
}

// Null pool 0x8269B618: g185:12921-13040.
std::uint32_t exactNullTake(std::uint8_t* base, std::uint32_t g, std::uint32_t size, std::uint32_t align)
{
    auto start = load(base, g + 0x3A44);
    if (!start)
        start = load(base, g + 0x34) + 60;
    const auto segment = load(base, g + 0x3A48), sideEnd = load(base, g + 0x3A3C), bracket = load(base, g + 0x33B0), next = load(base, g + 0x33B4);
    auto       buffer = (start + align - 1) & ~(align - 1);
    auto       end    = buffer + size;
    auto       seg    = segment;
    if (end <= sideEnd)
    {
        if (bracket)
        {
            const auto difference = next - segment;
            if (difference == 0xFFFFFFFF || (difference == 0 && bracket < end))
                return 0;
        }
        store(base, g + 0x3A44, end);
    }
    else
    {
        buffer = (load(base, g + 0x3A4C) + align - 1) & ~(align - 1);
        end    = buffer + size;
        if (bracket)
        {
            const auto difference = next - segment - 1;
            if (difference == 0xFFFFFFFF || (difference == 0 && bracket < end))
                return 0;
        }
        if (end > load(base, g + 0x3A50))
            return 0;
        seg += 1;
        store(base, g + 0x3A4C, end);
    }
    // 0x8269B158 returns at once when the GPU's segment is this one, or one behind with the buffer inside its block.
    const auto progress = load(base, load(base, g + 0x2A90) + 4);
    const auto ahead    = (seg - progress) & 3;
    if (ahead != 0 && !(ahead == 1 && end <= (progress & 0xFFFFFFFC)))
        fixtureStops("the fixture allocator would wait");
    return buffer;
}

// Side-buffer allocator 0x8269B818: g93:12757-12888.
std::uint32_t exactAllocate(std::uint8_t* base, std::uint32_t g, std::uint32_t dwords)
{
    if (base[g + 0x2ABD] & 0x20)
        return 0;
    const auto    size   = dwords << 2;
    const auto    pool   = load(base, g + 0x34CC);
    std::uint32_t buffer = 0;
    if (!pool)
        buffer = exactNullTake(base, g, size, 16);
    else if (load(base, pool + 152))
        buffer = exactFixedTake(base, g, size, 16);
    else
        fixtureStops("the fixture has no indirect allocator");
    const auto used = load(base, g + 0x3A54) + size;
    store(base, g + 0x3A54, used);
    if (used > load(base, g + 0x3A58) && load(base, g + 0x33B0) == 0)
    {
        const auto cursor = load(base, g + 0x30);
        store(base, g + 0x34, cursor + 160);
        store(base, g + 0x38, cursor);
        if (load(base, g + 0x3A4C) != load(base, g + 0x3A38))
            store(base, g + 0x3A44, load(base, g + 0x3A3C));
    }
    if (!buffer)
        base[g + 0x2ABD] |= 0x20;
    return buffer;
}

// Direct lowerer 0x826A3048: g63:13039-13816.
void exactLowererOriginal(PPCContext& ctx, std::uint8_t* base)
{
    const auto g = ctx.r3.u32;
    // g63:13055-13081
    const auto product      = std::uint32_t(std::int64_t(ctx.r6.s32) * std::int64_t(ctx.r9.s32));
    const auto vertexDwords = product >> 2;
    const auto indexDwords  = (ctx.r8.u32 & 4) ? ctx.r7.u32 : (ctx.r7.u32 + 1) >> 1;
    // g63:13084-13106: the stride byte of the call against the recorded one.
    const auto strideByte = std::uint8_t(ctx.r9.u32 >> 2);
    if (strideByte != base[g + 0x2E38] && load(base, g + 0x3198))
        store(base, g + 0x14, load(base, g + 0x14) | 0x80000);
    // 0x826ADD88's words are not emulated; the call is only judged by what it leaves.
    if (load(base, g + 0x14) & 0x1E0000)
        store(base, g + 0x14, load(base, g + 0x14) & ~0x1E0000U);
    // Of the flush groups only G+0x18 bit 0 is emulated (0x826ACEA0, g92:13099-13297), the one a previous draw leaves.
    for (const auto offset : { 0x00U, 0x04U, 0x08U, 0x0CU, 0x10U, 0x14U, 0x18U, 0x20U, 0x24U })
        if (load(base, g + offset))
            fixtureStops("the fixture does not emulate these flush groups");
    auto cursor = load(base, g + 0x30);
    if (const auto low = load(base, g + 0x1C))
    {
        if (low != 1)
            fixtureStops("the fixture does not emulate these flush groups");
        const unsigned lead = (cursor & 7) ? 2 : 1;
        cursor += 4 * (lead + 6 + 4);
        store(base, g + 0x1C, 0);
    }
    if (cursor > load(base, g + 0x38))
        fixtureStops("the fixture does not emulate the soft limit flush");
    store(base, g + 0x30, cursor);
    const auto vertex = exactAllocate(base, g, vertexDwords);
    const auto index  = exactAllocate(base, g, indexDwords);
    const auto slot   = load(base, ctx.r1.u32 + 84);
    if (!vertex || !index)
    {
        // g63:13797-13809
        store(base, g + 0x30, cursor);
        store(base, ctx.r10.u32, 0);
        store(base, slot, 0);
        ctx.r3.u64 = kLowerFail;
        return;
    }
    const bool tiled = base[g + 0x2ABC] & 1;
    // The ring words: 13 common, 5 more untiled, 14 more with the tile record (g63:13460-13769).
    const unsigned words = tiled ? 27 : 18;
    if (tiled)
    {
        const auto list = load(base, g + 0x33C8);
        if (list + 16 > load(base, g + 0x33CC))
            fixtureStops("the fixture does not grow the tile list");
        store(base, list, cursor + 4 * 13);
        store(base, g + 0x33C8, list + 16);
    }
    for (unsigned i = 0; i < words; ++i)
        store(base, cursor + 4 * (i + 1), 0xC0DE0000 + i);
    cursor += 4 * words;
    // g63:13772-13795
    store(base, g + 0x1C, load(base, g + 0x1C) | 1);
    store(base, g + 0x3484, cursor);
    store(base, g + 0x3488, vertex);
    store(base, g + 0x348C, index);
    store(base, g + 0x3490, vertexDwords);
    store(base, g + 0x3494, indexDwords);
    store(base, slot, vertex);
    store(base, ctx.r10.u32, index);
    if (lowererDeviates)
        store(base, g + 0x3A54, load(base, g + 0x3A54) + 4);
    ctx.r3.u64 = 0;
}

void sink(PPCContext& ctx, std::uint8_t* base)
{
    if (childBarrier)
        childBarrier->arrive_and_wait();
    const auto g = ctx.r3.u32;
    if (sinkFails)
    {
        store(base, g + 0x30, 0x5200);
        ctx.r3.u64 = 0;
        return;
    }
    store(base, g + 0x18, load(base, g + 0x18) | 1);
    store(base, g + 0x3484, 0x5300);
    store(base, g + 0x3488, 0x7000);
    ctx.r3.u64 = 0x7000;
}

void packets(PPCContext& ctx, std::uint8_t* base)
{
    const auto g = ctx.r3.u32;
    // A device outside the fixture's memory (a wrapping one) has nothing for the double to write.
    if (g > kGuestBytes - 0x40)
    {
        ctx.r3.u64 = 0x12345678;
        return;
    }
    store(base, g + 0x08, load(base, g + 0x08) | 2);
    store(base, g + 0x30, load(base, g + 0x30) + 16);
    ctx.r3.u64 = 0x12345678;
}

void original(std::uint32_t address, PPCContext& ctx, std::uint8_t* base)
{
    ++originalCalls;
    switch (address)
    {
        case 0x826A3048:
            if (exactLowerer)
                exactLowererOriginal(ctx, base);
            else
                lowerer(ctx, base);
            break;
        case 0x826A2B58:
            sink(ctx, base);
            break;
        case 0x826A3608:
            packets(ctx, base);
            break;
        default:
            ++ctx.r3.u64;
            break;
    }
}

// 0x826A2FF0: publishes the pending draw, G+0x30 = G+0x3484. The commit hook
// under test is the production one.
void fixtureSub826A2FF0(std::uint32_t, PPCContext& ctx, std::uint8_t* base)
{
    const auto g = ctx.r3.u32;
    store(base, g + 0x30, load(base, g + 0x3484));
}

// 0x826A3568: lowerer at 0x826A35AC; on zero copies and publishes G+0x3484 into G+0x30.
void fixtureSub826A3568(std::uint32_t, PPCContext& ctx, std::uint8_t* base)
{
    ++wrapperOriginals[0];
    if (outerEntered)
    {
        outerEntered->count_down();
        outerRelease->wait();
    }
    if (nestBuffer)
    {
        const auto lr = static_cast<std::uint32_t>(ctx.lr);
        ctx.r1.u64 -= 0xB0;
        ctx.lr = 0x826A3D00;
        sub_826A39F8(ctx, base);
        ctx.r1.u64 += 0xB0;
        ctx.lr = lr;
        return;
    }
    const auto g = ctx.r3.u32, lr = static_cast<std::uint32_t>(ctx.lr);
    ctx.r1.u64 -= 0xB0;
    for (int i = 0; i < outerChildren; ++i)
    {
        ctx.r3.u64 = g;
        ctx.lr     = replayChildCaller ? replayChildCaller : kIndexedUpLowererReturn;
        sub_826A3048(ctx, base);
    }
    if (outerChildren && ctx.r3.u32 == 0)
    {
        store(base, load(base, g + 0x3488), 0xCAFEF00D);
        store(base, load(base, g + 0x348C), 0x00010002);
        store(base, g + 0x30, load(base, g + 0x3484));
    }
    ctx.r1.u64 += 0xB0;
    ctx.lr = lr;
}

// 0x826A3000: sink at 0x826A3020; a null allocation skips the copy.
void fixtureSub826A3000(std::uint32_t, PPCContext& ctx, std::uint8_t* base)
{
    ++wrapperOriginals[1];
    const auto g = ctx.r3.u32, lr = static_cast<std::uint32_t>(ctx.lr);
    ctx.r1.u64 -= 0x80;
    for (int i = 0; i < outerChildren; ++i)
    {
        ctx.r3.u64 = g;
        ctx.lr     = replayChildCaller ? replayChildCaller : kNonindexedSinkReturn;
        sub_826A2B58(ctx, base);
    }
    if (const auto destination = ctx.r3.u32; outerChildren && destination)
    {
        store(base, destination, 0xFEEDFACE);
        store(base, g + 0x30, load(base, g + 0x3484));
        ctx.r3.u64 = destination + 4;
    }
    ctx.r1.u64 += 0x80;
    ctx.lr = lr;
}

void fixtureSub826A39F8(std::uint32_t, PPCContext& ctx, std::uint8_t* base)
{
    ++bufferOriginals;
    if (boundNests)
    {
        const auto g = ctx.r3.u32, lr = static_cast<std::uint32_t>(ctx.lr);
        ctx.r1.u64 -= 0x40;
        ctx.lr = 0x826A3D00;
        sub_826A3048(ctx, base);
        ctx.r1.u64 += 0x40;
        ctx.r3.u64 = g;
        ctx.lr     = lr;
    }
    if (nestUp)
    {
        const auto g = ctx.r3.u32, lr = static_cast<std::uint32_t>(ctx.lr);
        ctx.r1.u64 -= 0x40;
        ctx.lr = 0x826A3D00;
        if (nestUp == 1)
            sub_826A3568(ctx, base);
        else
            sub_826A3000(ctx, base);
        ctx.r1.u64 += 0x40;
        ctx.r3.u64 = g;
        ctx.lr     = lr;
    }
    packets(ctx, base);
}

void fixtureSub826AD150(std::uint32_t, PPCContext& ctx, std::uint8_t* base)
{
    ++ctx.r3.u64;
}

void fixtureSub826A7040(std::uint32_t, PPCContext& ctx, std::uint8_t* base)
{
    ++ctx.r3.u64;
}

void fixtureSub826A7138(std::uint32_t, PPCContext& ctx, std::uint8_t* base)
{
    ++ctx.r3.u64;
}

using Hook = void (*)(PPCContext&, std::uint8_t*);

constexpr std::array<Hook, kNativeDrawHookCount> kWrappers{ sub_826A39F8, sub_826A3568, sub_826A3000, sub_826A3048, sub_826A2B58, sub_826A3608 };

Hook wrapper(NativeDrawHook hook)
{
    return kWrappers[static_cast<std::size_t>(hook)];
}

// The dispatcher this file installed through install() and has not withdrawn.
const NativeDrawDispatcher* installedByTest = nullptr;

void install(NativeDrawDispatcher& dispatcher)
{
    UNSCOPED_INFO("only one dispatcher is installed at a time");
    REQUIRE(InstallNativeDrawDispatcher(dispatcher));
    installedByTest = &dispatcher;
}

void remove()
{
    UNSCOPED_INFO("an idle dispatcher is withdrawn promptly");
    REQUIRE(RemoveNativeDrawDispatcher(1s));
    installedByTest = nullptr;
}

// A dispatcher that withdraws itself before it is destroyed, so a failing
// REQUIRE cannot leave the draw hooks pointing at a dead dispatcher.
class ScopedDispatcher : public NativeDrawDispatcher
{
public:
    using NativeDrawDispatcher::NativeDrawDispatcher;

    ~ScopedDispatcher()
    {
        if (installedByTest != static_cast<const NativeDrawDispatcher*>(this))
            return;
        installedByTest = nullptr;
        // Best effort: a hook still running on another thread is waited for.
        (void)RemoveNativeDrawDispatcher(10s);
    }
};

std::vector<std::uint8_t> guestMemory(std::uint32_t vs = 0x2000, std::uint32_t ps = 0x2400)
{
    std::vector<std::uint8_t> memory(kGuestBytes);
    store(memory.data(), kGraphics + 0x3198, vs);
    store(memory.data(), kGraphics + 0x3194, ps);
    store(memory.data(), kGraphics + 0x2E2C, 0x2800);
    placeStack(memory.data(), kStack);
    return memory;
}

PPCContext entry(std::uint32_t caller)
{
    PPCContext ctx{};
    ctx.r1.u64  = kStack;
    ctx.r13.u64 = pcrRegister.value_or(kPcr);
    ctx.r3.u64  = kGraphics;
    ctx.r4.u64  = 4;
    ctx.r5.u64  = 0;
    ctx.r6.u64  = 3;
    ctx.r7.u64  = 6;
    ctx.r8.u64  = 0x3000;
    ctx.r9.u64  = 0;
    ctx.r10.u64 = 0x3100;
    ctx.f1.u64  = 0x3FF0000000000000ULL;
    ctx.lr      = caller;
    return ctx;
}

struct Outcome
{
    PPCContext                ctx;
    std::vector<std::uint8_t> memory;
};

// sub_825107A0 commits its direct lowerer call at 0x82510CE0, from the
// frame that called the lowerer.
void commit(std::uint8_t* memory, std::uint32_t graphics = kGraphics, std::uint32_t stack = kStack)
{
    PPCContext ctx{};
    ctx.r1.u64 = stack;
    ctx.r3.u64 = graphics;
    ctx.lr     = 0x82510CE4;
    sub_826A2FF0(ctx, memory);
}

Outcome run(NativeDrawHook hook, std::uint32_t caller, NativeDrawDispatcher* dispatcher)
{
    Outcome outcome{ entry(caller), guestMemory() };
    if (dispatcher)
        install(*dispatcher);
    wrapper(hook)(outcome.ctx, outcome.memory.data());
    if (NativeDrawDefersToCommit(hook, caller))
        commit(outcome.memory.data());
    if (dispatcher)
        remove();
    return outcome;
}

// General, count and floating-point registers, compared by value rather than padding bytes.
const std::array<PPCRegister PPCContext::*, 65> kRegisters{ &PPCContext::r0, &PPCContext::r1, &PPCContext::r2, &PPCContext::r3, &PPCContext::r4, &PPCContext::r5, &PPCContext::r6, &PPCContext::r7, &PPCContext::r8, &PPCContext::r9, &PPCContext::r10, &PPCContext::r11, &PPCContext::r12, &PPCContext::r13, &PPCContext::r14, &PPCContext::r15, &PPCContext::r16, &PPCContext::r17, &PPCContext::r18, &PPCContext::r19, &PPCContext::r20, &PPCContext::r21, &PPCContext::r22, &PPCContext::r23, &PPCContext::r24, &PPCContext::r25, &PPCContext::r26, &PPCContext::r27, &PPCContext::r28, &PPCContext::r29, &PPCContext::r30, &PPCContext::r31, &PPCContext::ctr, &PPCContext::f0, &PPCContext::f1, &PPCContext::f2, &PPCContext::f3, &PPCContext::f4, &PPCContext::f5, &PPCContext::f6, &PPCContext::f7, &PPCContext::f8, &PPCContext::f9, &PPCContext::f10, &PPCContext::f11, &PPCContext::f12, &PPCContext::f13, &PPCContext::f14, &PPCContext::f15, &PPCContext::f16, &PPCContext::f17, &PPCContext::f18, &PPCContext::f19, &PPCContext::f20, &PPCContext::f21, &PPCContext::f22, &PPCContext::f23, &PPCContext::f24, &PPCContext::f25, &PPCContext::f26, &PPCContext::f27, &PPCContext::f28, &PPCContext::f29, &PPCContext::f30, &PPCContext::f31 };

bool sameRegisters(const PPCContext& a, const PPCContext& b)
{
    if (a.lr != b.lr || a.msr != b.msr)
        return false;
    for (const auto member : kRegisters)
        if ((a.*member).u64 != (b.*member).u64)
            return false;
    return true;
}

// The dispatcher must leave every guest-visible register and memory effect unchanged.
void requireSameAbi(NativeDrawHook hook, std::uint32_t caller, NativeDrawDispatcher& dispatcher, const char* message)
{
    const auto plain    = run(hook, caller, nullptr);
    const auto observed = run(hook, caller, &dispatcher);
    UNSCOPED_INFO(message);
    REQUIRE((sameRegisters(plain.ctx, observed.ctx) && plain.memory == observed.memory));
}

// Set by the native_drain_census case, so fixtures it re-runs build census sequencers.
bool censusFixtures = false;

NativeDrawDispatchConfig skipConfig()
{
    NativeDrawDispatchConfig config;
    config.drainCensus = censusFixtures;
    config.mode        = NativeDrawMode::Skip;
    config.read        = readFixture;
    config.failed      = [](const NativeDrawFailure&)
    {
        UNSCOPED_INFO("skip mode must never fail");
        REQUIRE(false);
    };
    return config;
}

std::uint64_t reasonCount(const std::array<std::uint64_t, kNativeDrawReasonCount>& counts, NativeDrawReason reason)
{
    return counts[static_cast<std::size_t>(reason)];
}

// One root draw of `hook` with the tiling byte at G+0x2ABC set, and graphics
// pointer `graphics` (0 is unreadable to the census).
void drawWithTilingByte(NativeDrawHook hook, std::uint32_t caller, std::uint8_t tiling, NativeDrawDispatcher& dispatcher, std::uint32_t graphics = kGraphics)
{
    Outcome outcome{ entry(caller), guestMemory() };
    outcome.ctx.r3.u64 = graphics;
    store(outcome.memory.data(), kGraphics + kNativeDrawTilingFlagsOffset, std::uint32_t(tiling) << 24);
    install(dispatcher);
    wrapper(hook)(outcome.ctx, outcome.memory.data());
    if (NativeDrawDefersToCommit(hook, caller))
        commit(outcome.memory.data());
    remove();
}

void testRouteCensus()
{
    ScopedDispatcher dispatcher(skipConfig());
    const auto       drive = [&]
    {
        drawWithTilingByte(NativeDrawHook::IndexedBuffer, 0x8250C768, 0x00, dispatcher);
        drawWithTilingByte(NativeDrawHook::IndexedBuffer, 0x8250C768, 0x00, dispatcher);
        drawWithTilingByte(NativeDrawHook::IndexedBuffer, 0x8250C768, 0x20, dispatcher);
        drawWithTilingByte(NativeDrawHook::IndexedUp, 0x82303E90, 0x21, dispatcher);
        drawWithTilingByte(NativeDrawHook::NonindexedUp, 0x82304258, 0x80, dispatcher);
        drawWithTilingByte(NativeDrawHook::IndexedUpLowerer, 0x82510BFC, 0x00, dispatcher);
        drawWithTilingByte(NativeDrawHook::NonindexedSink, 0x8250E94C, 0x20, dispatcher);
        drawWithTilingByte(NativeDrawHook::AutomaticIndex, 0x82300000, 0x21, dispatcher);
        drawWithTilingByte(NativeDrawHook::IndexedBuffer, 0x8250C768, 0x00, dispatcher, 0);
    };

    // Off by default: nothing is counted.
    DEV_CVAR_SET(native_original_census, true);
    DEV_DO(TakeCensusCounts());
    originalCalls = 0;
    drive();
    const auto offOriginals = originalCalls.load();
    const auto offFrame     = dispatcher.CloseFrame();
    const auto off          = TakeNativeDrawCensus();
#if REREVVED_DEVELOPER
    {
        // The sink and the automatic index have no consume path, so every call is a NoConsume Original.
        // Other wrappers call the sink as a child, so the totals are compared rather than single calls.
        const auto counts = TakeCensusCounts();
        DEV_CVAR_SET(native_original_census, false);
        const auto noConsume = [&](CensusEntry entry)
        {
            const auto e = static_cast<std::size_t>(entry);
            return counts.enter[e] != 0 && counts.consumed[e] == 0 && counts.fault[e] == 0 && counts.original[e][static_cast<std::size_t>(CensusCause::NoConsume)] == counts.enter[e];
        };
        UNSCOPED_INFO("the original census counts the sink and the automatic index as NoConsume");
        REQUIRE((noConsume(CensusEntry::NonindexedSink) && noConsume(CensusEntry::AutomaticIndex)));
    }
#endif
    UNSCOPED_INFO("a disabled census counts nothing");
    REQUIRE((off.roots == std::array<std::uint64_t, kNativeDrawHookCount>{} && off.nested == off.roots && off.unread == off.roots));
    for (const auto& hook : off.tile)
        for (const auto count : hook)
        {
            UNSCOPED_INFO("a disabled census fills no histogram bucket");
            REQUIRE(count == 0);
        }
    UNSCOPED_INFO("a disabled census prints no histogram");
    REQUIRE(FormatNativeDrawCensus(off).find("draw_tile") == std::string::npos);

    EnableNativeDrawCensus(true);
    originalCalls = 0;
    drive();
    EnableNativeDrawCensus(false);
    const auto onOriginals = originalCalls.load();
    const auto onFrame     = dispatcher.CloseFrame();
    const auto on          = TakeNativeDrawCensus();
    // Counting must not change routing: Original runs the same and the same submissions result.
    UNSCOPED_INFO("a census leaves every Original call in place");
    REQUIRE((offOriginals != 0 && onOriginals == offOriginals));
    UNSCOPED_INFO("a census leaves submissions and outcomes unchanged");
    REQUIRE((onFrame.invocations == offFrame.invocations && onFrame.nested == offFrame.nested && onFrame.abandoned == offFrame.abandoned &&
             onFrame.attempted == offFrame.attempted && onFrame.admitted == offFrame.admitted && onFrame.skipped == offFrame.skipped &&
             onFrame.rejected == offFrame.rejected));
    // Roots per hook: the outer wrappers count once, not for their child.
    UNSCOPED_INFO("root invocations are counted once per hook");
    REQUIRE((on.roots == std::array<std::uint64_t, kNativeDrawHookCount>{ 4, 1, 1, 1, 1, 1 }));
    UNSCOPED_INFO("children of the outer wrappers count as nested");
    REQUIRE((on.nested == std::array<std::uint64_t, kNativeDrawHookCount>{ 0, 0, 0, 1, 1, 0 }));
    UNSCOPED_INFO("a null graphics pointer is unread");
    REQUIRE((on.unread == std::array<std::uint64_t, kNativeDrawHookCount>{ 1, 0, 0, 0, 0, 0 }));
    const auto hist = [&](NativeDrawHook hook, std::uint8_t byte)
    {
        return on.tile[static_cast<std::size_t>(hook)][byte];
    };
    std::uint64_t total = 0;
    for (const auto& hook : on.tile)
        for (const auto count : hook)
            total += count;
    UNSCOPED_INFO("the tiling byte histogram pins each root's value");
    REQUIRE((total == 8 && hist(NativeDrawHook::IndexedBuffer, 0x00) == 2 && hist(NativeDrawHook::IndexedBuffer, 0x20) == 1 &&
             hist(NativeDrawHook::IndexedUp, 0x21) == 1 && hist(NativeDrawHook::NonindexedUp, 0x80) == 1 &&
             hist(NativeDrawHook::IndexedUpLowerer, 0x00) == 1 && hist(NativeDrawHook::NonindexedSink, 0x20) == 1 &&
             hist(NativeDrawHook::AutomaticIndex, 0x21) == 1));
    const auto line = FormatNativeDrawCensus(on);
    UNSCOPED_INFO("the timing line fields are exact");
    REQUIRE(line == " draw_root_indexed_buffer=4 draw_root_indexed_up=1 draw_root_nonindexed_up=1 draw_root_indexed_up_lowerer=1 draw_root_nonindexed_sink=1 draw_root_automatic_index=1"
                    " draw_nested_indexed_up_lowerer=1 draw_nested_nonindexed_sink=1"
                    " draw_tile_indexed_buffer_00=2 draw_tile_indexed_buffer_20=1 draw_tile_indexed_buffer_unread=1 draw_tile_indexed_up_21=1 draw_tile_nonindexed_up_80=1"
                    " draw_tile_indexed_up_lowerer_00=1 draw_tile_nonindexed_sink_20=1 draw_tile_automatic_index_21=1");
    const auto reset = TakeNativeDrawCensus();
    UNSCOPED_INFO("a take resets the census");
    REQUIRE((reset.roots == std::array<std::uint64_t, kNativeDrawHookCount>{}));
}

using RecordedRoot = std::pair<NativeDrawSubmission, std::optional<NativeDrawReason>>;

void testNormalizationAndAbi()
{
    std::vector<RecordedRoot> roots;
    auto                      config = skipConfig();
    config.recorded                  = [&roots](const NativeDrawSubmission& submission, std::optional<NativeDrawReason> reason)
    {
        roots.emplace_back(submission, reason);
    };
    ScopedDispatcher dispatcher(std::move(config));
    requireSameAbi(NativeDrawHook::IndexedUp, 0x82303E90, dispatcher, "indexed-UP success keeps copies and cursor");
    requireSameAbi(NativeDrawHook::NonindexedUp, 0x82304258, dispatcher, "nonindexed-UP success keeps copy and return");
    requireSameAbi(NativeDrawHook::IndexedBuffer, 0x8250C768, dispatcher, "bound indexed keeps packets and return");
    requireSameAbi(NativeDrawHook::IndexedUpLowerer, 0x82510BFC, dispatcher, "direct lowerer keeps allocation outputs");
    requireSameAbi(NativeDrawHook::NonindexedSink, 0x8250E94C, dispatcher, "direct sink keeps allocation outputs");
    requireSameAbi(NativeDrawHook::AutomaticIndex, 0x82300000, dispatcher, "automatic index keeps packets");
    lowererFails = true;
    requireSameAbi(NativeDrawHook::IndexedUp, 0x82303E90, dispatcher, "lowerer failure skips copies and returns its code");
    lowererFails = false;
    sinkFails    = true;
    requireSameAbi(NativeDrawHook::NonindexedUp, 0x82304258, dispatcher, "sink allocation failure skips the copy");
    sinkFails = false;

    const auto counters = dispatcher.CloseFrame();
    UNSCOPED_INFO("closing a frame starts the next epoch");
    REQUIRE((counters.frame == 0 && dispatcher.CurrentFrame().frame == 1));
    // Eight roots plus one child under each of the four outer calls.
    UNSCOPED_INFO("outer wrappers fold their child into one submission");
    REQUIRE((counters.attempted == 8 && counters.nested == 4 && counters.abandoned == 0));
    UNSCOPED_INFO("invocation counts include nested children");
    REQUIRE((counters.invocations == std::array<std::uint64_t, kNativeDrawHookCount>{ 1, 2, 2, 3, 3, 1 }));
    UNSCOPED_INFO("without an admitter only the automatic index has a distinct reason");
    REQUIRE((reasonCount(counters.skipped, NativeDrawReason::NoNativeRoute) == 7 &&
             reasonCount(counters.skipped, NativeDrawReason::AutomaticIndex) == 1 && counters.admitted == 0));

    UNSCOPED_INFO("every root is recorded once, in order");
    REQUIRE(roots.size() == 8);
    const auto& indexed = roots[0].first;
    UNSCOPED_INFO("a submission keeps entry references, child and shader identity");
    REQUIRE((indexed.hook == NativeDrawHook::IndexedUp && indexed.caller == 0x82303E90 &&
             indexed.child == NativeDrawHook::IndexedUpLowerer &&
             indexed.childCaller == kIndexedUpLowererReturn && indexed.childResult == 0 &&
             indexed.vertexShader == 0x2000 && indexed.pixelShader == 0x2400 &&
             indexed.declaration == 0x2800 && indexed.Graphics() == kGraphics &&
             indexed.stack == kStack && indexed.arguments[7] == 0x3100 &&
             roots[0].second == NativeDrawReason::NoNativeRoute));
    UNSCOPED_INFO("a direct lowerer caller is its own submission");
    REQUIRE((roots[3].first.hook == NativeDrawHook::IndexedUpLowerer && roots[3].first.caller == 0x82510BFC &&
             !roots[3].first.child && !roots[3].first.nestingMismatch));
}

void testFailurePropagation()
{
    std::vector<RecordedRoot> roots;
    auto                      config = skipConfig();
    config.recorded                  = [&roots](const NativeDrawSubmission& submission, std::optional<NativeDrawReason> reason)
    {
        roots.emplace_back(submission, reason);
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    lowererFails = true;
    auto memory  = guestMemory();
    auto ctx     = entry(0x82303E90);
    sub_826A3568(ctx, memory.data());
    lowererFails = false;
    UNSCOPED_INFO("lowerer failure code reaches the caller unchanged");
    REQUIRE((ctx.r3.u32 == kLowerFail && load(memory.data(), kGraphics + 0x30) == 0x5000));
    UNSCOPED_INFO("the submission records the failing child and root result");
    REQUIRE((roots.size() == 1 && roots[0].first.result == kLowerFail && roots[0].first.childResult == kLowerFail));

    sinkFails = true;
    ctx       = entry(0x82304258);
    sub_826A3000(ctx, memory.data());
    sinkFails = false;
    UNSCOPED_INFO("a null sink allocation returns null through the outer wrapper");
    REQUIRE((ctx.r3.u32 == 0 && roots.size() == 2 && roots[1].first.childResult == 0 && roots[1].first.result == 0));

    // Unwinding Original produces no submission and resets per-thread nesting.
    originalThrows = true;
    ctx            = entry(0x82303E90);
    bool thrown    = false;
    try
    {
        sub_826A3568(ctx, memory.data());
    }
    catch (const std::runtime_error&)
    {
        thrown = true;
    }
    originalThrows = false;
    UNSCOPED_INFO("an Original exception propagates through every wrapper");
    REQUIRE((thrown && !nativeDrawThreadActive));
    ctx = entry(0x8250C768);
    sub_826A39F8(ctx, memory.data());
    remove();
    const auto counters = dispatcher.CurrentFrame();
    UNSCOPED_INFO("an unwound draw is abandoned and later draws are roots");
    REQUIRE((counters.abandoned == 1 && counters.attempted == 3 && counters.nested == 3));
}

// Defers run in order; declined roots drain; unwound roots abandon.
void testSequencer()
{
    struct Seen
    {
        std::thread::id thread;
        std::uint32_t   caller   = 0;
        std::uint64_t   sequence = 0;
        bool            deferred = false;
    };

    std::mutex              mutex;
    std::vector<Seen>       began, recorded, abandoned;
    constexpr std::uint32_t kDeferred = 0x8250C768, kInline = 0x8250CB98;
    auto                    config = skipConfig();
    config.sequenced               = true;
    config.defer                   = [](const NativeDrawSubmission& submission) -> std::shared_ptr<const void>
    {
        if (submission.caller != kDeferred && submission.caller != 0x82303E90)
            return nullptr;
        return std::make_shared<int>(7);
    };
    const auto note = [&](std::vector<Seen>& into, const NativeDrawSubmission& submission)
    {
        std::lock_guard lock(mutex);
        into.push_back({ std::this_thread::get_id(), submission.caller, submission.sequence, submission.deferral != nullptr });
    };
    config.began = [&](const NativeDrawSubmission& submission)
    {
        note(began, submission);
    };
    config.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
    {
        note(recorded, submission);
    };
    config.abandoned = [&](const NativeDrawSubmission& submission)
    {
        note(abandoned, submission);
    };
    ScopedDispatcher dispatcher(std::move(config));
    requireSameAbi(NativeDrawHook::IndexedBuffer, kDeferred, dispatcher, "a deferred root keeps Original effects");
    const auto guest = std::this_thread::get_id();
    install(dispatcher);
    auto memory = guestMemory();
    for (const std::uint32_t caller : { kDeferred, kDeferred, kInline, kDeferred })
    {
        auto ctx = entry(caller);
        sub_826A39F8(ctx, memory.data());
    }
    DrainNativeDraws();
    {
        std::lock_guard lock(mutex);
        UNSCOPED_INFO("every root, deferred or not, began and was recorded once drained");
        REQUIRE((recorded.size() == 5 && began.size() == 5));
        for (std::size_t i = 0; i < recorded.size(); ++i)
        {
            const bool deferred = recorded[i].caller == kDeferred;
            UNSCOPED_INFO("roots are numbered in entry order, deferred ones with their deferral");
            REQUIRE((recorded[i].sequence == i + 1 && recorded[i].deferred == deferred && began[i].deferred == deferred && began[i].caller == recorded[i].caller));
            UNSCOPED_INFO("deferred roots begin and record on the sequencer, declined ones on their guest thread");
            REQUIRE(((recorded[i].thread != guest) == deferred && (began[i].thread != guest) == deferred && (!deferred || recorded[i].thread == began[i].thread)));
        }
    }
    // An unwound deferred root reports no verdict; the sequencer abandons it.
    originalThrows = true;
    auto ctx       = entry(0x82303E90);
    bool thrown    = false;
    try
    {
        sub_826A3568(ctx, memory.data());
    }
    catch (const std::runtime_error&)
    {
        thrown = true;
    }
    originalThrows = false;
    remove();
    const auto      stats = dispatcher.Sequencer();
    std::lock_guard lock(mutex);
    UNSCOPED_INFO("an unwound deferred root is abandoned on the sequencer without a verdict");
    REQUIRE((thrown && abandoned.size() == 1 && abandoned[0].thread != guest && abandoned[0].deferred && recorded.size() == 5));
    UNSCOPED_INFO("the sequencer ran each deferred root once");
    REQUIRE((stats.posted == 5 && stats.ran == 5 && dispatcher.CurrentFrame().abandoned == 1));
}

// Scene hits the dispatcher finishes on its worker: entry order, drains, the declines, unwound
// and failing hits, and shutdown. A hit is staged by began as the assembler stages one.
void testSplitWorker()
{
    constexpr std::uint32_t kHit = 0x8250C768, kMiss = 0x8250CB98, kOther = 0x82304258;

    struct Gate
    {
        std::mutex              mutex;
        std::condition_variable changed;
        bool                    open = true, entered = false;

        void close()
        {
            std::lock_guard lock(mutex);
            open    = false;
            entered = false;
        }

        // Called by the finishing thread: reports it is here, then waits for the gate.
        void pass()
        {
            std::unique_lock lock(mutex);
            entered = true;
            changed.notify_all();
            changed.wait(lock, [&]
                         {
                             return open;
                         });
        }

        void waitEntered()
        {
            std::unique_lock lock(mutex);
            REQUIRE(changed.wait_for(lock, 10s, [&]
                                     {
                                         return entered;
                                     }));
        }

        void release()
        {
            {
                std::lock_guard lock(mutex);
                open = true;
            }
            changed.notify_all();
        }
    };

    struct Seen
    {
        std::mutex                 mutex;
        std::vector<std::string>   events;
        std::vector<std::uint64_t> sequences;
        std::thread::id            guest = std::this_thread::get_id();
        Gate                       gate;
        unsigned                   staged = 0, recorded = 0, abandoned = 0, offGuest = 0;
        bool                       failBegan = false;
        // With plans, each staged hit carries a distinct one as a captured hit does, and the callbacks record
        // each hit's identity, payload, plan and verdict in execution order.
        bool                     withPlans = false;
        std::vector<std::string> identities;

        void note(const char* kind, const NativeDrawSubmission& submission)
        {
            std::lock_guard lock(mutex);
            events.push_back(std::format("{}:{:08X}", kind, submission.caller));
        }

        // The conclusions in the order they happened, as caller letters.
        std::string concluded()
        {
            std::lock_guard lock(mutex);
            std::string     out;
            for (const auto& event : events)
                if (event.starts_with("hitRecorded:") || event.starts_with("recorded:"))
                    out += event.ends_with("8250C768") ? 'H' : event.ends_with("8250CB98") ? 'M'
                                                                                           : 'U';
            return out;
        }

        std::size_t indexOf(const std::string& event, std::size_t from = 0)
        {
            std::lock_guard lock(mutex);
            for (std::size_t i = from; i < events.size(); ++i)
                if (events[i] == event)
                    return i;
            return events.size();
        }
    };

    struct Setup
    {
        std::shared_ptr<Seen>             seen = std::make_shared<Seen>();
        std::unique_ptr<ScopedDispatcher> dispatcher;
    };

    const auto make = [&](bool worker, std::size_t capacity, bool gated, bool withPlan = false)
    {
        Setup setup;
        auto  seen               = setup.seen;
        auto  config             = skipConfig();
        config.splitWorker       = worker;
        config.sequencerCapacity = capacity;
        seen->withPlans          = withPlan;
        config.began             = [seen](const NativeDrawSubmission& submission)
        {
            if (submission.caller == kHit)
            {
                auto& hit = StageNativeDrawHit();
                {
                    std::lock_guard lock(seen->mutex);
                    hit.begin.depthSurface = ++seen->staged;
                }
                // The identity and payload are fixed here, at post time, on the guest thread.
                hit.block.constants[0] = std::uint8_t(hit.begin.depthSurface);
                hit.block.constants[1] = std::uint8_t(hit.begin.depthSurface * 7 + 3);
                if (seen->withPlans)
                {
                    auto plan    = std::make_shared<HitPlan>();
                    plan->native = std::make_shared<rerevved::gpu::NativeDrawReplayRecipe>();
                    plan->detail = std::format("plan {}", hit.begin.depthSurface);
                    plan->resolved.emplace_back(4, 0);
                    hit.block.plan = std::move(plan);
                }
                PublishNativeDrawHit();
                return;
            }
            seen->note("build", submission);
        };
        config.hitBegan = [seen, gated](const NativeDrawSubmission& submission, NativeDrawHit&)
        {
            seen->note("hitBegan", submission);
            if (gated)
                seen->gate.pass();
            if (seen->failBegan)
                throw std::runtime_error("fixture hit failure");
        };
        config.hitRecorded = [seen](const NativeDrawSubmission& submission, NativeDrawHit& hit, std::optional<NativeDrawReason> verdict)
        {
            seen->note("hitRecorded", submission);
            std::lock_guard lock(seen->mutex);
            seen->identities.push_back(std::format("id={} payload={},{} plan={} verdict={} sequence={}", hit.begin.depthSurface, hit.block.constants[0], hit.block.constants[1], hit.block.plan ? hit.block.plan->detail : std::string("none"), verdict ? int(*verdict) : -1, submission.sequence));
            ++seen->recorded;
            seen->sequences.push_back(submission.sequence);
            seen->offGuest += std::this_thread::get_id() != seen->guest;
        };
        config.hitAbandoned = [seen](const NativeDrawSubmission& submission, NativeDrawHit&)
        {
            seen->note("hitAbandoned", submission);
            std::lock_guard lock(seen->mutex);
            ++seen->abandoned;
        };
        config.recorded = [seen](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
        {
            seen->note("recorded", submission);
            std::lock_guard lock(seen->mutex);
            seen->sequences.push_back(submission.sequence);
        };
        setup.dispatcher = std::make_unique<ScopedDispatcher>(std::move(config));
        return setup;
    };
    auto       memory = guestMemory();
    const auto root   = [&](std::uint32_t caller)
    {
        auto ctx = entry(caller);
        if (caller == kOther)
            sub_826A3000(ctx, memory.data());
        else
            sub_826A39F8(ctx, memory.data());
    };
    // Every hit is finished or abandoned once, as its ledger record is.
    const auto settled = [](Seen& seen)
    {
        std::lock_guard lock(seen.mutex);
        return seen.staged == seen.recorded + seen.abandoned;
    };

    // Roots conclude in entry order, hits on the worker and the rest on the guest thread; a hit
    // after a hit drains nothing, and a root that is not a hit waits for the hits before it.
    {
        auto  setup = make(true, 4096, false);
        auto& seen  = *setup.seen;
        install(*setup.dispatcher);
        const auto before = NativeDrawSplitSnapshot();
        root(kHit);
        root(kHit);
        root(kHit);
        UNSCOPED_INFO("hits drain nothing");
        REQUIRE(setup.dispatcher->Sequencer().drainCalls == 0);
        root(kOther);
        const auto hitsBeforeOther = seen.indexOf("build:" + std::format("{:08X}", kOther));
        root(kHit);
        root(kMiss);
        root(kHit);
        DrainNativeDraws();
        remove();
        UNSCOPED_INFO("every root concluded in entry order: " + seen.concluded());
        REQUIRE(seen.concluded() == "HHHUHMH");
        {
            std::lock_guard lock(seen.mutex);
            UNSCOPED_INFO("the dispatcher numbered the roots in entry order");
            REQUIRE((seen.sequences.size() == 7 && std::ranges::is_sorted(seen.sequences) && seen.sequences.front() == 1 && seen.sequences.back() == 7));
            UNSCOPED_INFO("the five hits were finished on the worker");
            REQUIRE(seen.offGuest == 5);
        }
        // The other root built only after the three hits before it were recorded.
        UNSCOPED_INFO("a root that is not a hit begins after the hits before it concluded");
        REQUIRE(hitsBeforeOther < seen.events.size());
        std::size_t recordedBeforeBuild = 0;
        for (std::size_t i = 0; i < hitsBeforeOther; ++i)
            recordedBeforeBuild += seen.events[i].starts_with("hitRecorded:");
        REQUIRE(recordedBeforeBuild == 3);
        const auto after = NativeDrawSplitSnapshot();
        UNSCOPED_INFO("the posted hits are counted, and none was finished inline");
        REQUIRE((after.posted - before.posted == 5 && after.inlined == before.inlined && settled(seen)));
        const auto stats = setup.dispatcher->Sequencer();
        UNSCOPED_INFO("the sequencer ran each hit and measured its drains");
        REQUIRE((stats.posted == 5 && stats.ran == 5 && stats.drainCalls >= 4 && stats.maxDepth >= 1));
    }

    // A burst the worker takes in batches still concludes in order, and a drain returns after the last.
    {
        constexpr std::size_t kBurst = 200;
        auto                  setup  = make(true, 4096, true);
        auto&                 seen   = *setup.seen;
        // The first hit holds the worker, so the rest queue and leave as one batch.
        seen.gate.close();
        install(*setup.dispatcher);
        root(kHit);
        seen.gate.waitEntered();
        for (std::size_t i = 1; i < kBurst; ++i)
            root(kHit);
        seen.gate.release();
        DrainNativeDraws();
        const auto stats = setup.dispatcher->Sequencer();
        remove();
        {
            std::lock_guard lock(seen.mutex);
            UNSCOPED_INFO("every hit of the burst was recorded once, in entry order");
            REQUIRE((seen.sequences.size() == kBurst && std::ranges::is_sorted(seen.sequences) && seen.sequences.back() == kBurst));
        }
        UNSCOPED_INFO("a drain returns only after the whole burst ran");
        REQUIRE((stats.posted == kBurst && stats.ran == kBurst && settled(seen)));
    }

    // A clear, resolve or swap drains through DrainNativeDraws: it returns once the queued hits ran.
    {
        auto  setup = make(true, 4096, true);
        auto& seen  = *setup.seen;
        seen.gate.close();
        install(*setup.dispatcher);
        root(kHit);
        root(kHit);
        std::atomic<bool> drained{ false };
        std::thread       hook([&]
                               {
                             DrainNativeDraws();
                             drained = true;
                               });
        seen.gate.waitEntered();
        std::this_thread::sleep_for(30ms);
        UNSCOPED_INFO("the drain waits while a hit is unfinished");
        REQUIRE(!drained);
        seen.gate.release();
        hook.join();
        UNSCOPED_INFO("and returns with both hits recorded");
        REQUIRE((drained && seen.recorded == 2 && settled(seen)));
        remove();
        const auto stats = setup.dispatcher->Sequencer();
        UNSCOPED_INFO("a drain that found queued hits is counted with them");
        REQUIRE((stats.drains >= 1 && stats.drainedJobs >= 2));
    }

    // An unwound root is abandoned without a verdict.
    {
        auto  setup = make(true, 4096, false);
        auto& seen  = *setup.seen;
        install(*setup.dispatcher);
        originalThrows = true;
        auto ctx       = entry(kHit);
        bool thrown    = false;
        try
        {
            sub_826A3568(ctx, memory.data());
        }
        catch (const std::runtime_error&)
        {
            thrown = true;
        }
        originalThrows = false;
        root(kHit);
        DrainNativeDraws();
        remove();
        UNSCOPED_INFO("the unwound hit was abandoned, the next one finished");
        REQUIRE((thrown && seen.abandoned == 1 && seen.recorded == 1 && settled(seen)));
        UNSCOPED_INFO("the unwound hit was abandoned where it began");
        REQUIRE(seen.indexOf("hitAbandoned:" + std::format("{:08X}", kHit)) < seen.events.size());
    }

    // A hit whose finish fails is still recorded, never dropped.
    {
        auto  setup    = make(true, 4096, false);
        auto& seen     = *setup.seen;
        seen.failBegan = true;
        install(*setup.dispatcher);
        root(kHit);
        root(kMiss);
        DrainNativeDraws();
        remove();
        UNSCOPED_INFO("a failed hit begin leaves the hit recorded: " + seen.concluded());
        REQUIRE((seen.concluded() == "HM" && seen.abandoned == 0 && settled(seen)));
    }

    // Without a worker a hit is finished on the guest thread, after the roots before it.
    {
        auto  setup = make(false, 4096, false);
        auto& seen  = *setup.seen;
        install(*setup.dispatcher);
        const auto before = NativeDrawSplitSnapshot();
        root(kHit);
        root(kHit);
        remove();
        const auto after = NativeDrawSplitSnapshot();
        const auto none  = static_cast<std::size_t>(NativeDrawSplitDecline::NoSequencer);
        UNSCOPED_INFO("both hits were finished inline and counted as declined for want of a worker");
        REQUIRE((seen.recorded == 2 && seen.offGuest == 0 && settled(seen) && after.inlined[none] - before.inlined[none] == 2 && after.posted == before.posted));
    }

    // A full queue declines the hit that does not fit; it concludes inline, after those queued.
    {
        auto  setup = make(true, 1, true);
        auto& seen  = *setup.seen;
        seen.gate.close();
        install(*setup.dispatcher);
        const auto before = NativeDrawSplitSnapshot();
        root(kHit);
        seen.gate.waitEntered();
        root(kHit);
        std::thread opener([&]
                           {
                               std::this_thread::sleep_for(50ms);
                               seen.gate.release();
                           });
        root(kHit);
        opener.join();
        remove();
        const auto after = NativeDrawSplitSnapshot();
        const auto full  = static_cast<std::size_t>(NativeDrawSplitDecline::QueueFull);
        UNSCOPED_INFO("the third hit was declined for want of room, and all three concluded in order");
        REQUIRE((seen.concluded() == "HHH" && std::ranges::is_sorted(seen.sequences) && seen.recorded == 3 && seen.offGuest == 2 && settled(seen) &&
                 after.inlined[full] - before.inlined[full] == 1 && after.posted - before.posted == 2));
    }

    // Hits still queued when the dispatcher is withdrawn and destroyed are all finished.
    {
        auto setup = make(true, 4096, true);
        auto seen  = setup.seen;
        seen->gate.close();
        install(*setup.dispatcher);
        root(kHit);
        seen->gate.waitEntered();
        root(kHit);
        root(kHit);
        std::thread opener([&]
                           {
                               std::this_thread::sleep_for(50ms);
                               seen->gate.release();
                           });
        remove();
        setup.dispatcher.reset();
        opener.join();
        UNSCOPED_INFO("every queued hit was finished before the dispatcher was gone");
        REQUIRE((seen->recorded == 3 && seen->offGuest == 3 && settled(*seen)));
    }

    // The worker's prefetch of the queued hits is invisible: the roots conclude their events in order. The first hit
    // holds the worker so the rest leave as one batch (of none, one, fewer than the look-ahead, and more).
    for (const std::size_t queued : { std::size_t{ 0 }, std::size_t{ 1 }, std::size_t{ 3 }, std::size_t{ 40 } })
    {
        struct Outcome
        {
            std::vector<std::string>   events;
            std::vector<std::uint64_t> sequences;
            std::vector<std::string>   identities;
            NativeDrawSequencerStats   stats;
            bool                       settledAll = false;
        };

        const auto run = [&]()
        {
            auto  setup = make(true, 4096, true, true);
            auto& seen  = *setup.seen;
            seen.gate.close();
            install(*setup.dispatcher);
            root(kHit);
            seen.gate.waitEntered();
            for (std::size_t i = 0; i < queued; ++i)
                root(kHit);
            seen.gate.release();
            DrainNativeDraws();
            Outcome out;
            out.stats = setup.dispatcher->Sequencer();
            remove();
            std::lock_guard lock(seen.mutex);
            out.events     = seen.events;
            out.sequences  = seen.sequences;
            out.identities = seen.identities;
            out.settledAll = seen.staged == seen.recorded + seen.abandoned;
            return out;
        };
        const auto on = run();
        UNSCOPED_INFO("prefetch changes no event or its order, with " + std::to_string(queued) + " hits queued behind the first");
        REQUIRE(on.settledAll);
        UNSCOPED_INFO("every hit keeps its identity, payload, plan and verdict, in execution order");
        REQUIRE(on.identities.size() == queued + 1);
        for (std::size_t i = 0; i < on.identities.size(); ++i)
            REQUIRE(on.identities[i].starts_with(std::format("id={} ", i + 1)));
        REQUIRE((on.stats.posted == queued + 1 && on.stats.ran == queued + 1));
        UNSCOPED_INFO("every hit behind the first of its batch is prefetched once");
        REQUIRE(on.stats.prefetchJobs == (queued ? queued - 1 : 0));
        REQUIRE(on.stats.prefetchBatches == (queued >= 2 ? 1U : 0U));
    }

    // The staging policy over a batch that mixes hits and other jobs: each job behind the first is looked at once
    // per stage, a job that is not a hit is skipped, and nothing at or past the end of the batch is read.
    for (const std::size_t count : { std::size_t{ 0 }, std::size_t{ 1 }, std::size_t{ 2 }, std::size_t{ 3 }, std::size_t{ 7 }, std::size_t{ 8 }, std::size_t{ 9 }, std::size_t{ 25 } })
    {
        std::vector<HitBlock>    blocks(count + 1);
        std::vector<std::size_t> looked(count + 8, 0);
        const auto               isHit = [](std::size_t j)
        {
            return j % 3 != 1;
        };
        const auto hitAt = [&](std::size_t j) noexcept -> const HitBlock*
        {
            ++looked[j];
            return isHit(j) ? &blocks[j] : nullptr;
        };
        std::size_t started = PrefetchHitsPrime(count, hitAt);
        for (std::size_t running = 0; running < count; ++running)
            started += PrefetchHitsAhead(running, count, hitAt);
        std::size_t expectedHits = 0;
        for (std::size_t j = 1; j < count; ++j)
            expectedHits += isHit(j);
        UNSCOPED_INFO("batch of " + std::to_string(count));
        REQUIRE(started == expectedHits);
        REQUIRE(looked[0] == 0);
        for (std::size_t j = 1; j < looked.size(); ++j)
            REQUIRE(looked[j] == (j < count ? std::size_t(HitPrefetchStage::Count) : 0));
    }
}

// The queued reader cannot run early and conceal an EndTiling ordering error.
void testResolveTilingDrain(bool drain)
{
    using namespace rerevved::gpu;
    constexpr std::array<std::uint32_t, 6> fetch{ 0x8A000002, 0x1DBB0086, 0x0059E4FF, 0x00A80C14, 0x00000003, 0x00000218 };
    std::string                            error;
    NativeTextureMemoryRanges              ranges;
    REQUIRE(GetNativeTextureMemoryRanges(fetch, ranges, error));
    const auto registry = std::make_shared<ResolveSurfaceRegistry>();
    const auto stored   = [](std::uint64_t mark, bool staged)
    {
        NativeRenderFrameTexture texture{ ResolveSurfaceTexture(mark), staged ? 640U : 1280U, 720, staged ? NativeDrawReplayTextureFormat::R32Uint : NativeDrawReplayTextureFormat::Rgba8, ResolveSurfaceKey(mark), true };
        texture.importedWords = staged ? NativeGuestWordPacking::Color8888 : NativeGuestWordPacking::None;
        return texture;
    };
    const auto record = [&](std::uint64_t mark, bool staged, std::uint32_t x, bool admit)
    {
        ResolveSurfaceRecord value;
        value.mark             = mark;
        value.destEnd          = std::uint64_t(ranges.base.address) + ranges.base.size;
        value.packing          = staged ? NativeGuestWordPacking::Color8888 : NativeGuestWordPacking::None;
        value.staged           = staged;
        value.copy.copyControl = 0x00100000;
        value.copy.destBase    = 0x1DBB0000;
        value.copy.destPitch   = 0x02D00500;
        value.copy.destInfo    = 0x01000302;
        value.copy.destFetch   = fetch;
        value.copy.rectX       = x;
        value.copy.destX       = x;
        value.copy.rectWidth   = staged ? 640 : 1280;
        value.copy.rectHeight  = 720;
        value.copy.packing     = staged ? GuestResolvePacking::Color8888Words : GuestResolvePacking::HostRgba8;
        registry->Record(value);
        if (admit)
            registry->Admit(mark, stored(mark, staged));
    };
    record(10, false, 0, true);
    record(20, true, 0, true);
    record(21, true, 640, false);

    std::mutex                                       mutex;
    std::condition_variable                          changed;
    bool                                             entered = false, released = false;
    std::vector<std::optional<ResolveSurfaceLookup>> observed;
    rerevved::tests::CallbackChecks                  callbackChecks;
    auto                                             config = skipConfig();
    config.sequenced                                        = true;
    config.defer                                            = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
    {
        return std::make_shared<int>(1);
    };
    config.began = [&](const NativeDrawSubmission& draw)
    {
        {
            std::unique_lock lock(mutex);
            entered = true;
            changed.notify_all();
            changed.wait(lock, [&]
                         {
                             return released;
                         });
        }
        callbackChecks.Require(draw.deferral != nullptr, "the surface reader runs as deferred work");
        const auto      lookup = registry->Find(fetch, true);
        std::lock_guard lock(mutex);
        observed.push_back(lookup);
    };
    config.failed = [&](const NativeDrawFailure&)
    {
        callbackChecks.Require(false, "the surface reader must not fail dispatch");
    };
    auto             memory = guestMemory();
    auto             ctx    = entry(0x8250C768);
    ScopedDispatcher dispatcher(std::move(config));

    struct Restore
    {
        std::shared_ptr<ResolveSurfaceRegistry> previous;
        std::mutex&                             mutex;
        std::condition_variable&                changed;
        bool&                                   released;

        ~Restore()
        {
            // Wake before ScopedDispatcher withdraws and joins its worker.
            {
                std::lock_guard lock(mutex);
                released = true;
            }
            changed.notify_all();
            PublishResolveSurfaces(previous);
        }
    } restore{ PublishedResolveSurfaces(), mutex, changed, released };

    const auto release = [&]
    {
        {
            std::lock_guard lock(mutex);
            released = true;
        }
        changed.notify_all();
    };
    unsigned barriers = 0;
    if (drain)
        registry->SetBarrier([&]
                             {
                                 ++barriers;
                                 release();
                                 DrainNativeDraws();
                             });
    install(dispatcher);
    PublishResolveSurfaces(registry);
    sub_826A39F8(ctx, memory.data());
    {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, 10s, [&]
                                 {
                                     return entered;
                                 }));
        REQUIRE(observed.empty());
    }
    ObserveResolveSurfaceTiling();
    const auto pending = registry->Find(fetch, true);
    REQUIRE((pending && std::holds_alternative<NativeResolvedTextureMiss>(*pending) &&
             std::get<NativeResolvedTextureMiss>(*pending) == NativeResolvedTextureMiss::Unmodeled));
    registry->Admit(21, stored(21, true));
    // Also wakes the control, or a queued reader if the observer missed its barrier.
    release();
    DrainNativeDraws();
    callbackChecks.Verify();
    REQUIRE(barriers == (drain ? 1U : 0U));
    {
        std::lock_guard lock(mutex);
        REQUIRE((observed.size() == 1 && observed[0] && std::holds_alternative<ResolveSurfaceBinding>(*observed[0])));
        const auto& value = std::get<ResolveSurfaceBinding>(*observed[0]);
        REQUIRE((value.mark == (drain ? 10U : 20U) && value.version == (drain ? 1U : 2U)));
    }
    ctx = entry(0x8250C768);
    sub_826A39F8(ctx, memory.data());
    DrainNativeDraws();
    callbackChecks.Verify();
    {
        std::lock_guard lock(mutex);
        REQUIRE((observed.size() == 2 && observed[1] && std::holds_alternative<ResolveSurfaceBinding>(*observed[1])));
        const auto& value = std::get<ResolveSurfaceBinding>(*observed[1]);
        REQUIRE((value.mark == 20 && value.version == 2 && value.texture.frameTextureId == ResolveSurfaceTexture(20)));
        const auto imported = registry->Import(value.texture.frameTextureId);
        REQUIRE((imported && imported->persistentKey == ResolveSurfaceKey(20) && imported->width == 1280 && imported->height == 720 &&
                 imported->format == NativeDrawReplayTextureFormat::R32Uint && imported->importedWords == NativeGuestWordPacking::Color8888));
    }
    REQUIRE((dispatcher.Sequencer().posted == 2 && dispatcher.Sequencer().ran == 2));
    remove();
}

// Callback self-removal never waits; timeouts keep the dispatcher withdrawn.
// An inline root builds in began, before it is counted, and still sees the frame that is open.
void testInlineFrame()
{
    std::vector<std::uint64_t> began, recorded;
    auto                       config = skipConfig();
    config.began                      = [&](const NativeDrawSubmission& submission)
    {
        began.push_back(submission.frame);
    };
    config.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
    {
        recorded.push_back(submission.frame);
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    auto memory = guestMemory();
    for (int frame = 0; frame < 3; ++frame)
    {
        auto ctx = entry(0x8250C768);
        sub_826A39F8(ctx, memory.data());
        dispatcher.CloseFrame();
    }
    UNSCOPED_INFO("the build of an inline root names the frame the dispatcher counts it in");
    REQUIRE((began == std::vector<std::uint64_t>{ 0, 1, 2 } && recorded == began));
}

// The worker polls for the next job before it sleeps: jobs still run once and in order, a drain
// returns after the last, and shutdown ends a long poll.
void testSequencerSpin()
{
    constexpr std::uint32_t kDeferred = 0x8250C768;
    constexpr std::size_t   kRoots    = 40;

    const auto run = [&](std::uint32_t spinUs, bool gaps)
    {
        std::mutex                 mutex;
        std::vector<std::uint64_t> recorded;
        auto                       config = skipConfig();
        config.sequenced                  = true;
        config.sequencerSpinMicroseconds  = spinUs;
        config.defer                      = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
        {
            return std::make_shared<int>(1);
        };
        config.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
        {
            std::lock_guard lock(mutex);
            recorded.push_back(submission.sequence);
        };
        auto dispatcher = std::make_unique<ScopedDispatcher>(std::move(config));
        install(*dispatcher);
        auto memory = guestMemory();
        for (std::size_t i = 0; i < kRoots; ++i)
        {
            auto ctx = entry(kDeferred);
            sub_826A39F8(ctx, memory.data());
            if (gaps)
                std::this_thread::sleep_for(500us);
        }
        DrainNativeDraws();
        {
            std::lock_guard lock(mutex);
            UNSCOPED_INFO("a drain returns after every job ran, once and in entry order");
            REQUIRE((recorded.size() == kRoots && std::ranges::is_sorted(recorded) && std::ranges::adjacent_find(recorded) == recorded.end()));
        }
        const auto stats = dispatcher->Sequencer();
        UNSCOPED_INFO("every posted job ran");
        REQUIRE((stats.posted >= kRoots && stats.ran == stats.posted));
        remove();
        // The worker is polling or asleep now; destroying the sequencer must not wait out the poll.
        const auto started = std::chrono::steady_clock::now();
        dispatcher.reset();
        const auto shutdown = std::chrono::steady_clock::now() - started;
        UNSCOPED_INFO("shutdown ends a worker poll that has most of its length left");
        REQUIRE((spinUs == 0 || shutdown < std::chrono::microseconds(spinUs / 2)));
        return stats;
    };

    const auto off = run(0, false);
    UNSCOPED_INFO("a zero spin never polls");
    REQUIRE((off.spinTakes == 0 && off.spinSleeps == 0 && off.wakes <= off.posted));

    // Posts during a poll find the worker awake, so they do not all signal it.
    const auto spinning = run(5'000'000, true);
    UNSCOPED_INFO("a worker that polls between posts is signalled less than once per post");
    REQUIRE(spinning.wakes < spinning.posted);
}

// A drain that finds a backlog the worker is finishing job by job keeps polling past one spin length, so it
// returns without the wait: it still returns only after every job ran, in order, and a zero spin never polls.
void testSequencerDrainProgress()
{
    constexpr std::uint32_t kDeferred = 0x8250C768;
    constexpr std::size_t   kRounds   = 200;
    constexpr std::size_t   kJobs     = 20;

    const auto loop = [&](std::uint32_t spinUs)
    {
        std::vector<std::uint64_t> order;
        auto                       config = skipConfig();
        config.sequenced                  = true;
        config.sequencerSpinMicroseconds  = spinUs;
        config.defer                      = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
        {
            return std::make_shared<int>(1);
        };
        // Each job takes about 10 us, so a backlog of twenty outlasts a 50 us spin while jobs keep finishing.
        config.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
        {
            order.push_back(submission.sequence);
            const auto until = std::chrono::steady_clock::now() + 10us;
            while (std::chrono::steady_clock::now() < until)
            {
            }
        };
        auto dispatcher = std::make_unique<ScopedDispatcher>(std::move(config));
        install(*dispatcher);
        auto memory = guestMemory();
        for (std::size_t round = 0; round < kRounds; ++round)
        {
            for (std::size_t job = 0; job < kJobs; ++job)
            {
                auto ctx = entry(kDeferred);
                sub_826A39F8(ctx, memory.data());
            }
            dispatcher->Drain();
            UNSCOPED_INFO("a drain returns after every job posted before it ran");
            REQUIRE(order.size() == (round + 1) * kJobs);
        }
        UNSCOPED_INFO("the jobs ran once and in entry order");
        REQUIRE((std::ranges::is_sorted(order) && std::ranges::adjacent_find(order) == order.end()));
        const auto stats = dispatcher->Sequencer();
        UNSCOPED_INFO("every posted job ran once");
        REQUIRE((stats.posted == kRounds * kJobs && stats.ran == stats.posted));
        remove();
        return stats;
    };

    const auto off = loop(0);
    UNSCOPED_INFO("a zero spin never takes the lock-free drain paths");
    REQUIRE((off.drainPolls == 0 && off.drainSleeps == 0));
    const auto spinning = loop(50);
    UNSCOPED_INFO("a lock-free drain that found work is neither a poll nor a sleep twice");
    REQUIRE(spinning.drainPolls + spinning.drainSleeps <= spinning.drainCalls);
    // The backlog is worked off steadily, so most drains end while polling; a stalled worker would sleep them all.
    UNSCOPED_INFO("most drains of a steadily finishing backlog end without the wait: polls " + std::to_string(spinning.drainPolls) + " sleeps " + std::to_string(spinning.drainSleeps));
    REQUIRE(spinning.drainPolls > spinning.drainSleeps);
}

// With a spin length a drain looks for work without the mutex, then falls back to the wait:
// it still returns only after every posted job ran, and still honours a deadline.
void testSequencerDrainPoll()
{
    constexpr std::uint32_t kDeferred = 0x8250C768;
    constexpr std::size_t   kRounds   = 2000;

    const auto loop = [&](std::uint32_t spinUs)
    {
        // Written by the worker's job, read here after Drain: the drain must order them.
        std::size_t ran                  = 0;
        auto        config               = skipConfig();
        config.sequenced                 = true;
        config.sequencerSpinMicroseconds = spinUs;
        config.defer                     = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
        {
            return std::make_shared<int>(1);
        };
        config.recorded = [&](const NativeDrawSubmission&, std::optional<NativeDrawReason>)
        {
            ++ran;
        };
        auto dispatcher = std::make_unique<ScopedDispatcher>(std::move(config));
        install(*dispatcher);
        auto        memory = guestMemory();
        std::size_t drains = 0;
        for (std::size_t i = 0; i < kRounds; ++i)
        {
            auto ctx = entry(kDeferred);
            sub_826A39F8(ctx, memory.data());
            dispatcher->Drain();
            ++drains;
            UNSCOPED_INFO("a drain returns only after the job posted before it ran");
            REQUIRE(ran == i + 1);
        }
        const auto stats = dispatcher->Sequencer();
        UNSCOPED_INFO("every drain call counts, with or without the mutex");
        REQUIRE(stats.drainCalls == drains);
        UNSCOPED_INFO("every posted job ran once");
        REQUIRE((stats.posted == kRounds && stats.ran == kRounds));
        remove();
        return stats;
    };

    const auto off = loop(0);
    UNSCOPED_INFO("a zero spin never takes the lock-free drain paths");
    REQUIRE((off.drainPolls == 0 && off.drainSleeps == 0));
    const auto spinning = loop(1'000'000);
    UNSCOPED_INFO("a lock-free drain that found work is neither a poll nor a sleep twice");
    REQUIRE(spinning.drainPolls + spinning.drainSleeps <= spinning.drainCalls);

    // A job that blocks keeps a drain with a passed deadline from returning true.
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    entered = false, release = false;
    auto                    config   = skipConfig();
    config.sequenced                 = true;
    config.sequencerSpinMicroseconds = 200;
    config.defer                     = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
    {
        return std::make_shared<int>(1);
    };
    config.began = [&](const NativeDrawSubmission&)
    {
        std::unique_lock lock(mutex);
        entered = true;
        changed.notify_all();
        changed.wait(lock, [&]
                     {
                         return release;
                     });
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    auto memory = guestMemory();
    auto ctx    = entry(kDeferred);
    sub_826A39F8(ctx, memory.data());
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&]
                     {
                         return entered;
                     });
    }
    // The blocked job is released before any check, so a failure cannot hang the teardown.
    const bool passedDeadline = dispatcher.Drain(std::chrono::steady_clock::now() - 1ms);
    const bool shortDeadline  = dispatcher.Drain(std::chrono::steady_clock::now() + 2ms);
    auto       stats          = dispatcher.Sequencer();
    {
        std::lock_guard lock(mutex);
        release = true;
    }
    changed.notify_all();
    UNSCOPED_INFO("a drain whose deadline passed returns false while a job is blocked");
    REQUIRE(!passedDeadline);
    UNSCOPED_INFO("a drain with a short deadline returns false while a job is blocked");
    REQUIRE(!shortDeadline);
    UNSCOPED_INFO("both drains found work and fell through to the wait");
    REQUIRE((stats.drainCalls == 2 && stats.drainSleeps == 2 && stats.drainPolls == 0));
    UNSCOPED_INFO("a drain returns true once the blocked job finished");
    REQUIRE(dispatcher.Drain(std::chrono::steady_clock::now() + 10s));
    stats = dispatcher.Sequencer();
    remove();
    UNSCOPED_INFO("the blocked job ran");
    REQUIRE((stats.ran == 1 && stats.drainCalls == 3));
}

// native_draw_drain_stats: a drain behind queued jobs is filed under its call site with the jobs it
// found and the time it waited; with the option off no counter moves.
void testSequencerDrainStats()
{
    constexpr std::uint32_t kDeferred = 0x8250C768;
    constexpr std::size_t   kRoots    = 6;

    const auto run = [&](bool statsOn)
    {
        std::mutex              mutex;
        std::condition_variable changed;
        bool                    entered = false, release = false;
        auto                    config   = skipConfig();
        config.sequenced                 = true;
        config.sequencerSpinMicroseconds = 100;
        config.drainStats                = statsOn;
        config.defer                     = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
        {
            return std::make_shared<int>(1);
        };
        // The first job holds the worker, so the rest queue behind it.
        config.began = [&](const NativeDrawSubmission&)
        {
            std::unique_lock lock(mutex);
            entered = true;
            changed.notify_all();
            changed.wait(lock, [&]
                         {
                             return release;
                         });
        };
        // Only a stats-on sequencer zeroes the counters, so each run starts from zero here.
        ResetNativeDrawDrainStats();
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        auto memory = guestMemory();
        for (std::size_t i = 0; i < kRoots; ++i)
        {
            auto ctx = entry(kDeferred);
            sub_826A39F8(ctx, memory.data());
        }
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&]
                         {
                             return entered;
                         });
        }
        std::thread drainer([&]
                            {
                                dispatcher.Drain(NativeDrawDrainSite::Clear);
                            });
        // With stats on, release the jobs only once the drain's entry record is visible, so it
        // sampled all six; without, give the drain a moment. The poll is bounded.
        if (statsOn)
        {
            const auto until = std::chrono::steady_clock::now() + 5s;
            while (SnapshotNativeDrawDrainStats().sites[static_cast<std::size_t>(NativeDrawDrainSite::Clear)].calls == 0 && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(1ms);
        }
        else
            std::this_thread::sleep_for(20ms);
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        changed.notify_all();
        drainer.join();
        const auto stats = SnapshotNativeDrawDrainStats();
        remove();
        return stats;
    };

    const auto on    = run(true);
    const auto clear = on.sites[static_cast<std::size_t>(NativeDrawDrainSite::Clear)];
    UNSCOPED_INFO("one clear drain found all six jobs outstanding, six being in the 4-9 bin");
    REQUIRE((clear.calls == 1 && clear.jobsSum == kRoots && clear.jobsMax == kRoots && clear.jobsAtEntry[2] == 1 && clear.jobsAtEntry[0] == 0));
    UNSCOPED_INFO("the worker was running a job at entry");
    REQUIRE(clear.workerState[0] == 1);
    UNSCOPED_INFO("the drain found work at entry, so it left by one of the three waiting paths and took time");
    REQUIRE((clear.exits[0] == 0 && clear.exits[1] + clear.exits[2] + clear.exits[3] == 1));
    REQUIRE(clear.waitNanoseconds[1] + clear.waitNanoseconds[2] + clear.waitNanoseconds[3] > 0);
    UNSCOPED_INFO("the worker timed each ended root it ran");
    REQUIRE((on.jobs[1] == kRoots && on.jobNanoseconds[1] > 0));

    const auto    off  = run(false);
    std::uint64_t seen = 0;
    for (const auto& site : off.sites)
        seen += site.calls + site.jobsSum + site.jobsMax;
    for (std::size_t i = 0; i < off.jobs.size(); ++i)
        seen += off.jobs[i] + off.jobNanoseconds[i];
    UNSCOPED_INFO("with the option off no counter moves");
    REQUIRE(seen == 0);
}

// The integer after " <name>=" in a census line.
std::uint64_t censusField(const std::string& line, const std::string& name)
{
    const auto key = " " + name + "=";
    const auto at  = line.find(key);
    UNSCOPED_INFO("the census line names " + name);
    REQUIRE(at != std::string::npos);
    return std::stoull(line.substr(at + key.size()));
}

// The number after " <name>=" in a census line.
double censusValue(const std::string& line, const std::string& name)
{
    const auto key = " " + name + "=";
    const auto at  = line.find(key);
    UNSCOPED_INFO("the census line names " + name);
    REQUIRE(at != std::string::npos);
    return std::stod(line.substr(at + key.size()));
}

// Within every bucket: pending within outstanding and within held, draws since the event within held,
// maxima within sums, and nothing without an event. On the line, the low bound within the high one.
void requireCensusBuckets(const DrainCensusWindow& window)
{
    for (std::size_t cls = 0; cls < kDrainCensusClassCount; ++cls)
        for (const auto& bucket : window.classes[cls])
        {
            UNSCOPED_INFO(std::string(kDrainCensusClassNames[cls]) + ": pending within outstanding and held, draws since the event within held, maxima within sums");
            REQUIRE((bucket.pendingSum <= bucket.jobsSum && bucket.pendingMax <= bucket.jobsMax && bucket.jobsMax <= bucket.jobsSum && bucket.pendingSum <= bucket.heldSum && bucket.sinceEvent <= bucket.heldSum &&
                     bucket.readerOnlySum <= bucket.sinceEvent));
            UNSCOPED_INFO(std::string(kDrainCensusClassNames[cls]) + ": a bucket without events holds nothing");
            REQUIRE((bucket.events || (!bucket.jobsSum && !bucket.pendingSum && !bucket.heldSum && !bucket.sinceEvent && !bucket.sinceResolve)));
        }
    const auto line = FormatDrainCensus(window, 1);
    UNSCOPED_INFO("the low bound is within the high one: " + line);
    REQUIRE(censusValue(line, "low_ms_per_swap") <= censusValue(line, "high_ms_per_swap"));
}

// The events of class `cls` on either thread.
std::uint64_t censusEvents(const DrainCensusWindow& window, DrainCensusClass cls)
{
    return window.classes[std::size_t(cls)][0].events + window.classes[std::size_t(cls)][1].events;
}

// Disables the census however the case leaves.
struct CensusScope
{
    explicit CensusScope(bool on)
    {
        EnableDrainCensus(on);
        censusFixtures = on;
    }

    ~CensusScope()
    {
        censusFixtures = false;
        EnableDrainCensus(false);
    }
};

// One resource hook call as its entry and Original would make it: `result` is r3 when Original returns.
void resourceHook(GuestResourceHook which, std::uint32_t r3, std::uint32_t r4, std::uint32_t r5, std::uint32_t result = 1, const std::function<void()>& inside = {})
{
    PPCContext ctx{};
    ctx.r1.u64 = kStack;
    ctx.r3.u64 = r3;
    ctx.r4.u64 = r4;
    ctx.r5.u64 = r5;
    GuestResourceScope observed(which, ctx);
    if (inside)
        inside();
    ctx.r3.u64 = result;
}

// native_drain_census: bind V to stream 0, hold the worker on the first of N draws, lock V, draw once
// inside the lock window, unlock. The lock finds N jobs outstanding and N pending; the unlock one more.
void testDrainCensus()
{
    constexpr std::uint32_t kDeferred = 0x8250C768, kBuffer = 0x40001000;
    constexpr std::size_t   kRoots = 5;

    struct Result
    {
        DrainCensusWindow    window;
        std::uint64_t        posted = 0;
        NativeDrawDrainStats stats;
    };

    const auto run = [&](bool censusOn)
    {
        // Before the census takes its job baseline.
        ResetNativeDrawDrainStats();
        CensusScope             scope(censusOn);
        std::mutex              mutex;
        std::condition_variable changed;
        bool                    entered = false, release = false;
        auto                    config   = skipConfig();
        config.sequenced                 = true;
        config.sequencerSpinMicroseconds = 100;
        config.defer                     = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
        {
            return std::make_shared<int>(1);
        };
        config.began = [&](const NativeDrawSubmission&)
        {
            std::unique_lock lock(mutex);
            entered = true;
            changed.notify_all();
            changed.wait(lock, [&]
                         {
                             return release;
                         });
        };
        // The resource hooks observe only while a registry is published.
        auto mirrors = std::make_shared<GuestResourceMirrors>(GuestResourceMirrors::Config{});
        PublishGuestResourceMirrors(mirrors);
        Result           result;
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        auto       memory = guestMemory();
        const auto draw   = [&]
        {
            auto ctx = entry(kDeferred);
            sub_826A39F8(ctx, memory.data());
        };
        resourceHook(GuestResourceHook::SetStreamSource, kGraphics, 0, kBuffer);
        for (std::size_t i = 0; i < kRoots; ++i)
            draw();
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&]
                         {
                             return entered;
                         });
        }
        resourceHook(GuestResourceHook::LockCore, kBuffer, 0, 0);
        // The lock observer reads the object's header to name it, which needs a kernel; this is what it
        // hands the registry for a vertex buffer.
        mirrors->Locked(GuestResourceKind::VertexBuffer, kBuffer);
        draw();
        resourceHook(GuestResourceHook::UnlockCore, kBuffer, 0, 0);
        resourceHook(GuestResourceHook::ReleaseResource, kBuffer, 0, 0);
        result.posted = dispatcher.Sequencer().posted;
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        changed.notify_all();
        dispatcher.Drain(NativeDrawDrainSite::Other);
        result.window = TakeDrainCensus();
        result.stats  = SnapshotNativeDrawDrainStats();
        remove();
        PublishGuestResourceMirrors(nullptr);
        return result;
    };

    const auto  on = run(true);
    const auto& w  = on.window;
    const auto  at = [&](DrainCensusClass cls) -> const DrainCensusBucket&
    {
        return w.classes[std::size_t(cls)][0];
    };
    requireCensusBuckets(w);
    const auto& lock = at(DrainCensusClass::Lock);
    UNSCOPED_INFO("one lock, on the drawing thread, found the N held jobs outstanding and pending, N draws after the bind");
    REQUIRE((lock.events == 1 && lock.jobsSum == kRoots && lock.jobsMax == kRoots && lock.pendingSum == kRoots && lock.heldSum == kRoots && lock.sinceEvent == kRoots && lock.sinceResolve == kRoots));
    UNSCOPED_INFO("the locked buffer was bound with draws since its bind, at the lock and at the unlock");
    REQUIRE((w.bindings[0][std::size_t(DrainCensusBinding::BoundDrawn)] == 1 && w.bindings[1][std::size_t(DrainCensusBinding::BoundDrawn)] == 1));
    const auto& unlock = at(DrainCensusClass::Unlock);
    UNSCOPED_INFO("the unlock found one more job, and only the draw inside the lock window pending");
    REQUIRE((unlock.events == 1 && unlock.jobsSum == kRoots + 1 && unlock.pendingSum == 1 && unlock.heldSum == 1 && unlock.sinceEvent == 1));
    UNSCOPED_INFO("one indexed-buffer draw was issued inside the lock window, of N + 1, all on one thread");
    REQUIRE((w.draws[std::size_t(DrainCensusFamily::IndexedBuffer)] == kRoots + 1 && w.inLockWindow[std::size_t(DrainCensusFamily::IndexedBuffer)] == 1));
    REQUIRE((w.drawsByThread[0] == kRoots + 1 && w.drawThreadChanges == 1 && w.drawThreadOverflow == 0));
    UNSCOPED_INFO("a release that left a reference is counted, and is no destroy");
    REQUIRE((w.releaseCalls == 1 && at(DrainCensusClass::Destroy).events == 0));
    UNSCOPED_INFO("nothing came from another thread, and the worker posted and timed every draw");
    for (const auto& perClass : w.classes)
        REQUIRE(perClass[1].events == 0);
    REQUIRE((on.posted == kRoots + 1 && w.workerPosted == kRoots + 1 && w.workerJobs == kRoots + 1 && w.workerJobNanoseconds > 0));

    // The line against the counts this fixture made: 2 events, 2N + 1 jobs outstanding at them, N + 1
    // pending and held, and C1's projection of the outstanding jobs.
    const auto line = FormatDrainCensus(w, 1);
    UNSCOPED_INFO("the line: " + line);
    REQUIRE((censusField(line, "events") == 2 && censusField(line, "lock") == 1 && censusField(line, "unlock") == 1));
    REQUIRE((censusField(line, "jobs_at_events") == 2 * kRoots + 1 && censusField(line, "pending_at_events") == kRoots + 1 && censusField(line, "held_at_events") == kRoots + 1));
    REQUIRE((censusField(line, "reader_records") == kRoots + 1 && censusField(line, "worker_posted") == kRoots + 1 && censusField(line, "c1_reader_only") == 0));
    const double c1 = double(2 * kRoots + 1) * 2000.0 / 1246.0 * 3.0 / 1000.0;
    REQUIRE(line.find(std::format(" c1_ms={:.3f} c1_ms_per_swap={:.3f} ", c1, c1)) != std::string::npos);
    REQUIRE((censusField(line, "in_lock_indexed_buffer") == 1 && censusField(line, "lock_bound_drawn") == 1 && censusField(line, "draw_threads") == 1));

    const auto    off  = run(false);
    std::uint64_t seen = off.window.releaseCalls + off.window.workerJobs + off.window.workerJobNanoseconds + off.window.workerPosted;
    for (const auto& perClass : off.window.classes)
        for (const auto& bucket : perClass)
            seen += bucket.events + bucket.jobsSum + bucket.pendingSum;
    for (std::size_t i = 0; i < kDrainCensusFamilyCount; ++i)
        seen += off.window.draws[i] + off.window.inLockWindow[i];
    for (const auto count : off.window.drawsByThread)
        seen += count;
    for (const auto& site : off.stats.sites)
        seen += site.calls;
    for (std::size_t i = 0; i < off.stats.jobs.size(); ++i)
        seen += off.stats.jobs[i] + off.stats.jobNanoseconds[i];
    UNSCOPED_INFO("with the option off no census or drain counter moves");
    REQUIRE(seen == 0);
}

// One fixture event per class, each against the count this case made, so a class that stops counting
// fails here. No dispatcher is installed, so every event finds no job outstanding.
void testDrainCensusClasses()
{
    constexpr std::uint32_t kFirst = 0x50000000, kSecond = 0x50000040, kRange = 0x0A000000;
    CensusScope             scope(true);
    auto                    mirrors = std::make_shared<GuestResourceMirrors>(GuestResourceMirrors::Config{});
    PublishGuestResourceMirrors(mirrors);
    const auto registration = [](std::uint32_t header, std::uint32_t address)
    {
        GuestResourceRegistration made;
        made.kind      = GuestResourceKind::VertexBuffer;
        made.header    = header;
        made.words     = { address | 3, 256U << 2 };
        made.ranges[0] = { address, 256 };
        return made;
    };

    // Draws: a non-indexed run at the start, then IB, IB, an indexed UP (a second run) and every direct
    // family, which continue that run.
    run(NativeDrawHook::NonindexedUp, 0x82304258, nullptr);
    run(NativeDrawHook::IndexedBuffer, 0x8250C768, nullptr);
    run(NativeDrawHook::IndexedBuffer, 0x8250C768, nullptr);
    run(NativeDrawHook::IndexedUp, 0x82303E90, nullptr);
    run(NativeDrawHook::IndexedUpLowerer, 0x82510BFC, nullptr);
    run(NativeDrawHook::NonindexedSink, 0x8250E94C, nullptr);
    run(NativeDrawHook::AutomaticIndex, 0x82300000, nullptr);

    // A disjoint registration is no event; one overlapping it is.
    mirrors->Register(registration(kFirst, kRange));
    mirrors->Register(registration(kSecond, kRange + 0x80));
    // A guest store fault on the mirrored range is one; any other invalidation of it, and any on an
    // unmirrored page, is not.
    GuestResourceMirrors::WriteNotice(mirrors.get(), kRange + 0x10, 4, false);
    GuestResourceMirrors::WriteNotice(mirrors.get(), kRange + 0x10, 4, true);
    GuestResourceMirrors::WriteNotice(mirrors.get(), 0x0C000000, 4, false);
    // A shader create moves the epoch; so does the destroy below, of an object no mirror holds as a buffer.
    resourceHook(GuestResourceHook::CreatePixelShader, 0, 0, 0);
    // One draw, then a destroy with a free nested in it. The destroy is sampled at its entry and filed at
    // its return, after the free, which keeps the draw both saw.
    run(NativeDrawHook::IndexedBuffer, 0x8250C768, nullptr);
    constexpr std::uint64_t kDraws = 8;
    resourceHook(GuestResourceHook::ReleaseResource, 0x50000100, 0, 0, 0, []
                 {
                     resourceHook(GuestResourceHook::FreePhysical, 0x0B000000, 0, 0);
                 });
    // The guest fetch patcher, a lock and its unlock, and a device reset.
    {
        auto memory = guestMemory();
        auto ctx    = entry(0x826ADA3C);
        sub_826AD150(ctx, memory.data());
        // A resolve, a clear and a tiling end are records the lock below holds, though no draw.
        DrainNativeDraws(NativeDrawDrainSite::Resolve);
        DrainNativeDraws(NativeDrawDrainSite::Clear);
        NoteDrainCensusRecord(DrainCensusRecord::Tiling);
        resourceHook(GuestResourceHook::LockCore, kFirst, 0, 0);
        mirrors->Locked(GuestResourceKind::VertexBuffer, kFirst);
        resourceHook(GuestResourceHook::UnlockCore, kFirst, 0, 0);
        auto reset = entry(0x82300000);
        sub_8268CE90(reset, memory.data());
    }
    const auto window = TakeDrainCensus();
    PublishGuestResourceMirrors(nullptr);

    requireCensusBuckets(window);
    const auto count = [&](DrainCensusClass cls)
    {
        return censusEvents(window, cls);
    };
    UNSCOPED_INFO("each class counted exactly the events this case made");
    CHECK(count(DrainCensusClass::Run) == 2);
    CHECK(count(DrainCensusClass::Register) == 1);
    CHECK(window.registerDisjoint == 1);
    CHECK(count(DrainCensusClass::NoticeLb) == 1);
    CHECK(count(DrainCensusClass::Epoch) == 2);
    CHECK(count(DrainCensusClass::Destroy) == 1);
    CHECK(count(DrainCensusClass::Free) == 1);
    CHECK(count(DrainCensusClass::PatchGuest) == 1);
    CHECK(count(DrainCensusClass::Lock) == 1);
    CHECK(count(DrainCensusClass::Unlock) == 1);
    CHECK(count(DrainCensusClass::Reset) == 1);
    CHECK(count(DrainCensusClass::PatchReplay) == 0);
    CHECK((window.releaseCalls == 1 && window.noticeOther == 1));
    UNSCOPED_INFO("the free nested in the destroy kept the draw both saw");
    CHECK((window.classes[std::size_t(DrainCensusClass::Free)][0].sinceEvent == 1 && window.classes[std::size_t(DrainCensusClass::Destroy)][0].sinceEvent == 0));
    UNSCOPED_INFO("the lock held the three records since the patcher, and each record kind was counted");
    const auto& lock = window.classes[std::size_t(DrainCensusClass::Lock)][0];
    CHECK((lock.recordsSinceEvent == 3 && lock.sinceEvent == 0 && lock.heldSum == 3));
    CHECK((window.records == std::array<std::uint64_t, kDrainCensusRecordCount>{ 1, 1, 1, 0 } && window.runMissed == 0));
    UNSCOPED_INFO("every family was counted once per draw, the UP wrappers' child calls not at all");
    const std::array<std::uint64_t, kDrainCensusFamilyCount> families{ 3, 1, 1, 1, 1, 1 };
    for (std::size_t i = 0; i < kDrainCensusFamilyCount; ++i)
        CHECK(window.draws[i] == families[i]);
    const auto line = FormatDrainCensus(window, 1);
    UNSCOPED_INFO("the line totals the events above: " + line);
    REQUIRE(censusField(line, "events") == 12);
    REQUIRE(censusField(line, "reader_records") == kDraws);
    REQUIRE(censusField(line, "run_draws_since_event") == 3);
}

// Join on assertion failure as well as on the normal path. These workers do not use stop tokens.
class ScopedThread
{
public:
    template <class F>
    explicit ScopedThread(F&& body)
    : thread(std::forward<F>(body))
    {
    }

    ScopedThread(ScopedThread&&) noexcept = default;

    ~ScopedThread()
    {
        if (thread.joinable())
            thread.join();
    }

    void join()
    {
        thread.join();
    }

private:
    std::thread thread;
};

// native_draw_drain_help: a resolve's drain prepares the hits queued behind a held worker, each hit is joined
// once in post order and prepared once, the worker prepares later hits while a drain holds the one it needs,
// only the resolve sites help, a throwing callback costs nothing, and the conclusions equal the option-off run's.
// A prepare callback gets the hit const, so it cannot make the one write a preparation could leave on a hit.
static_assert(std::is_same_v<decltype(NativeDrawDispatchConfig::hitPrepare), std::function<void(const NativeDrawHit&, const NativeDrawHitPrepared&, NativeDrawHitResult&)>>);
template <class Hit>
concept ReadsGuestWords = requires(Hit& hit, std::uint32_t& word) { hit.ReadGuestWord(0, 0, word); };
static_assert(!ReadsGuestWords<const NativeDrawHit>);

void testDrainHelp()
{
    constexpr std::uint32_t kHit   = 0x8250C768;
    constexpr unsigned      kHits  = 8;
    constexpr unsigned      kThrow = 4;

    struct Seen
    {
        std::mutex                 mutex;
        std::condition_variable    changed;
        bool                       holdWorker = false, workerEntered = false;
        bool                       holdPrepare = false, prepareEntered = false;
        std::thread::id            drainer;
        unsigned                   staged = 0;
        std::vector<unsigned>      joins;
        std::atomic<bool>          joinFailedOnce{ false };
        std::vector<unsigned>      prepares = std::vector<unsigned>(kHits + 1);
        std::vector<unsigned>      preparedByDrainer;
        std::vector<std::string>   identities, began, joinedAtBegin;
        std::vector<std::uint64_t> sequences;

        // Blocks while `held`, reporting `entered` first; bounded so a broken run fails instead of hanging.
        void hold(bool& held, bool& entered, std::unique_lock<std::mutex>& lock)
        {
            entered = true;
            changed.notify_all();
            changed.wait_for(lock, 10s, [&]
                             {
                                 return !held;
                             });
        }

        void release(bool& held)
        {
            {
                std::lock_guard lock(mutex);
                held = false;
            }
            changed.notify_all();
        }

        bool waitFor(bool& flag)
        {
            std::unique_lock lock(mutex);
            return changed.wait_for(lock, 10s, [&]
                                    {
                                        return flag;
                                    });
        }
    };

    struct Run
    {
        std::shared_ptr<Seen>    seen = std::make_shared<Seen>();
        NativeDrawSequencerStats stats;
    };

    enum class Hold
    {
        Worker,  // the first hit holds the worker until the drain has prepared the rest
        Prepare, // the drain's first prepare is held until the worker has prepared every later hit
    };

    auto memory = guestMemory();
    // fault: 0 none; 1 the join of one hit throws after applying its delta, and the prepare of the next throws; 2 and 3 the
    // prepare of one hit, when made off its turn, sets a result and then throws (2) or sets a failure as its answer (3),
    // as a callback that did not know would; 4 the join of one hit throws once, before applying its delta.
    const auto run = [&](bool help, NativeDrawDrainSite site, Hold hold, int fault)
    {
        Run  out;
        auto seen                = out.seen;
        seen->holdWorker         = true;
        seen->holdPrepare        = hold == Hold::Prepare;
        auto config              = skipConfig();
        config.splitWorker       = true;
        config.sequencerCapacity = 4096;
        config.drainHelp         = help;
        config.began             = [seen](const NativeDrawSubmission& submission)
        {
            if (submission.caller != kHit)
                return;
            auto& hit = StageNativeDrawHit();
            {
                std::lock_guard lock(seen->mutex);
                hit.begin.depthSurface = ++seen->staged;
            }
            hit.block.constants[0] = std::uint8_t(hit.begin.depthSurface * 5 + 1);
            PublishNativeDrawHit();
        };
        config.hitJoin = [seen, fault](NativeDrawHit& hit, NativeDrawHitPrepared& block)
        {
            if (fault == 4 && hit.begin.depthSurface == kThrow && !seen->joinFailedOnce.exchange(true))
                throw std::runtime_error("fixture join failure before its delta");
            {
                std::lock_guard lock(seen->mutex);
                seen->joins.push_back(hit.begin.depthSurface);
            }
            if (fault == 1 && hit.begin.depthSurface == kThrow)
            {
                block.joined = true;
                throw std::runtime_error("fixture join failure");
            }
        };
        config.hitPrepare = [seen, fault](const NativeDrawHit& hit, const NativeDrawHitPrepared&, NativeDrawHitResult& out)
        {
            const auto       id = hit.begin.depthSurface;
            std::unique_lock lock(seen->mutex);
            ++seen->prepares.at(id);
            if (std::this_thread::get_id() == seen->drainer)
                seen->preparedByDrainer.push_back(id);
            if (seen->holdPrepare && std::this_thread::get_id() == seen->drainer)
                seen->hold(seen->holdPrepare, seen->prepareEntered, lock);
            if (fault == 1 && id == kThrow + 1)
                throw std::runtime_error("fixture prepare failure");
            if ((fault == 2 || fault == 3) && id == kThrow + 1 && (out.helped || out.early))
            {
                out.detail = "partial";
                out.done   = true;
                if (fault == 2)
                    throw std::runtime_error("fixture prepare failure after its answer");
                out.failure = std::make_exception_ptr(std::runtime_error("fixture failure as the answer"));
                return;
            }
            out.detail = std::format("prepared {}", id);
            out.done   = true;
        };
        config.hitBegan = [seen](const NativeDrawSubmission& submission, NativeDrawHit& hit)
        {
            std::unique_lock          lock(seen->mutex);
            const NativeDrawHitResult none;
            auto*                     block  = CurrentNativeDrawHitPrepared();
            const auto&               result = block ? block->Answer() : none;
            seen->began.push_back(std::format("{} done={} helped={} detail={}", hit.begin.depthSurface, result.done, result.helped, result.detail));
            seen->joinedAtBegin.push_back(std::format("{} joined={} failure={}", hit.begin.depthSurface, block && block->joined, block && block->joinFailure != nullptr));
            if (hit.begin.depthSurface == 1 && seen->holdWorker)
                seen->hold(seen->holdWorker, seen->workerEntered, lock);
            static_cast<void>(submission);
        };
        config.hitRecorded = [seen](const NativeDrawSubmission& submission, NativeDrawHit& hit, std::optional<NativeDrawReason> verdict)
        {
            std::lock_guard lock(seen->mutex);
            seen->identities.push_back(std::format("id={} payload={} verdict={} sequence={}", hit.begin.depthSurface, hit.block.constants[0], verdict ? int(*verdict) : -1, submission.sequence));
            seen->sequences.push_back(submission.sequence);
        };
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        const auto root = [&]
        {
            auto ctx = entry(kHit);
            sub_826A39F8(ctx, memory.data());
        };
        root();
        UNSCOPED_INFO("the worker holds the first hit");
        REQUIRE(seen->waitFor(seen->workerEntered));
        for (unsigned i = 1; i < kHits; ++i)
            root();
        std::thread drainer([&]
                            {
                                {
                                    std::lock_guard lock(seen->mutex);
                                    seen->drainer = std::this_thread::get_id();
                                }
                                dispatcher.Drain(site);
                            });
        // Bounded polls of the counters; a run that never reaches them releases anyway and fails below.
        const auto until = [&](const auto& done)
        {
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            while (!done() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
        };
        if (help && site == NativeDrawDrainSite::Resolve && hold == Hold::Worker)
            until([&]
                  {
                      return dispatcher.Sequencer().helpJobs >= kHits - 1;
                  });
        else if (help && site == NativeDrawDrainSite::Resolve)
        {
            UNSCOPED_INFO("the drain holds the second hit's prepare");
            REQUIRE(seen->waitFor(seen->prepareEntered));
        }
        else
            std::this_thread::sleep_for(20ms);
        seen->release(seen->holdWorker);
        if (hold == Hold::Prepare && help && site == NativeDrawDrainSite::Resolve)
        {
            until([&]
                  {
                      return dispatcher.Sequencer().helpWorkerWaits >= 1;
                  });
            seen->release(seen->holdPrepare);
        }
        drainer.join();
        DrainNativeDraws();
        remove();
        out.stats = dispatcher.Sequencer();
        return out;
    };
    // Whether `ids` are 1 to kHits in order, but for `skip`, a hit whose join was given up at its turn.
    const auto ordered = [](const std::vector<unsigned>& ids, unsigned skip = 0)
    {
        unsigned want = 1;
        for (const auto id : ids)
        {
            if (want == skip)
                ++want;
            if (id != want++)
                return false;
        }
        if (want == skip)
            ++want;
        return want == kHits + 1;
    };

    for (const int fault : { 0, 1, 2, 3, 4 })
    {
        // The hit whose preparation is left to its finish, and how many hits the callbacks prepared.
        const unsigned failedId = fault == 4 ? kThrow : kThrow + 1;
        const unsigned prepared = fault == 4 ? kHits - 1 : kHits;
        const auto     off      = run(false, NativeDrawDrainSite::Resolve, Hold::Worker, fault);
        UNSCOPED_INFO("with the option off the callbacks never run and no counter moves");
        REQUIRE((off.seen->joins.empty() && std::ranges::count(off.seen->prepares, 0U) == kHits + 1 && !off.stats.helpOn && off.stats.helpJobs == 0));
        REQUIRE((off.seen->identities.size() == kHits && std::ranges::is_sorted(off.seen->sequences)));

        const auto on = run(true, NativeDrawDrainSite::Resolve, Hold::Worker, fault);
        UNSCOPED_INFO("the conclusions, their payloads and numbers are the option-off run's");
        REQUIRE(on.seen->identities == off.seen->identities);
        UNSCOPED_INFO("every hit was joined once in post order and prepared once");
        REQUIRE((ordered(on.seen->joins) && std::ranges::count(on.seen->prepares, 1U) == prepared));
        UNSCOPED_INFO("the drain prepared every hit behind the held one, lowest first, and the worker the first");
        auto byDrainer = std::vector<unsigned>{ 2, 3, 4, 5, 6, 7, 8 };
        if (fault == 4)
            std::erase(byDrainer, kThrow);
        REQUIRE((on.stats.helpOn && on.stats.helpDrains == 1 && on.stats.helpJobs == kHits - 1 && on.seen->preparedByDrainer == byDrainer));
        UNSCOPED_INFO("the worker began each hit after its prepare, a drain's marked as helped");
        for (unsigned i = 0; i < kHits; ++i)
        {
            const auto id     = i + 1;
            const bool failed = fault && id == failedId;
            const auto want   = std::format("{} done={} helped={} detail={}", id, !failed, !failed && id != 1, failed ? "" : std::format("prepared {}", id));
            UNSCOPED_INFO(on.seen->began[i] + " against " + want);
            REQUIRE(on.seen->began[i] == want);
        }

        const auto ahead = run(true, NativeDrawDrainSite::Resolve, Hold::Prepare, fault);
        UNSCOPED_INFO("while the drain held the second hit, the worker prepared the later ones and then waited for it");
        REQUIRE((ahead.seen->identities == off.seen->identities && ordered(ahead.seen->joins) && std::ranges::count(ahead.seen->prepares, 1U) == prepared));
        REQUIRE((ahead.stats.helpJobs == 1 && ahead.stats.helpWorkerAhead == kHits - 2 && ahead.stats.helpWorkerWaits >= 1 && ahead.seen->preparedByDrainer == std::vector<unsigned>{ 2 }));
        if (fault == 4)
        {
            UNSCOPED_INFO("a join that threw before its delta was retried behind no later hit, and the block is joined at its turn: " + on.seen->joinedAtBegin[kThrow - 1]);
            REQUIRE(on.seen->joinedAtBegin[kThrow - 1] == std::format("{} joined=true failure=false", kThrow));
        }
        else if (fault)
        {
            UNSCOPED_INFO("a hit the worker prepared ahead of its turn and failed is unprepared at its turn, not a failure kept: " + ahead.seen->began[kThrow]);
            REQUIRE(ahead.seen->began[kThrow] == std::format("{} done=false helped=false detail=", kThrow + 1));
        }
        if (fault == 1)
        {
            UNSCOPED_INFO("a join that threw leaves its block joined with the failure, so the finish never joins it again: " + on.seen->joinedAtBegin[kThrow - 1]);
            REQUIRE(on.seen->joinedAtBegin[kThrow - 1] == std::format("{} joined=true failure=true", kThrow));
        }

        for (const auto site : { NativeDrawDrainSite::Clear, NativeDrawDrainSite::Other })
        {
            const auto other = run(true, site, Hold::Worker, fault);
            UNSCOPED_INFO("a drain at another site prepares nothing; the worker prepares every hit it joins, and a join given up at its turn is the finish's");
            REQUIRE((other.seen->identities == off.seen->identities && ordered(other.seen->joins, fault == 4 ? kThrow : 0) && std::ranges::count(other.seen->prepares, 1U) == prepared));
            REQUIRE((other.stats.helpJobs == 0 && other.stats.helpDrains == 0 && other.seen->preparedByDrainer.empty()));
        }
    }

    // Hits still queued when the dispatcher is withdrawn and destroyed are joined, prepared and finished.
    {
        auto seen          = std::make_shared<Seen>();
        seen->holdWorker   = true;
        auto config        = skipConfig();
        config.splitWorker = true;
        config.drainHelp   = true;
        config.began       = [seen](const NativeDrawSubmission& submission)
        {
            if (submission.caller != kHit)
                return;
            auto& hit = StageNativeDrawHit();
            {
                std::lock_guard lock(seen->mutex);
                hit.begin.depthSurface = ++seen->staged;
            }
            PublishNativeDrawHit();
        };
        config.hitJoin = [seen](NativeDrawHit& hit, NativeDrawHitPrepared&)
        {
            std::lock_guard lock(seen->mutex);
            seen->joins.push_back(hit.begin.depthSurface);
        };
        config.hitPrepare = [seen](const NativeDrawHit& hit, const NativeDrawHitPrepared&, NativeDrawHitResult&)
        {
            std::lock_guard lock(seen->mutex);
            ++seen->prepares.at(hit.begin.depthSurface);
        };
        config.hitBegan = [seen](const NativeDrawSubmission&, NativeDrawHit& hit)
        {
            std::unique_lock lock(seen->mutex);
            if (hit.begin.depthSurface == 1)
                seen->hold(seen->holdWorker, seen->workerEntered, lock);
        };
        config.hitRecorded = [seen](const NativeDrawSubmission& submission, NativeDrawHit&, std::optional<NativeDrawReason>)
        {
            std::lock_guard lock(seen->mutex);
            seen->sequences.push_back(submission.sequence);
        };
        auto dispatcher = std::make_unique<ScopedDispatcher>(std::move(config));
        install(*dispatcher);
        for (unsigned i = 0; i < kHits; ++i)
        {
            auto ctx = entry(kHit);
            sub_826A39F8(ctx, memory.data());
            if (i == 0)
                REQUIRE(seen->waitFor(seen->workerEntered));
        }
        ScopedThread opener([&]
                            {
                                std::this_thread::sleep_for(50ms);
                                seen->release(seen->holdWorker);
                            });
        remove();
        dispatcher.reset();
        opener.join();
        UNSCOPED_INFO("every queued hit was joined in order, prepared once and finished before the dispatcher was gone");
        REQUIRE((ordered(seen->joins) && std::ranges::count(seen->prepares, 1U) == kHits && seen->sequences.size() == kHits));
    }
}

// native_draw_prepare_worker: a second thread joins and prepares queued hits ahead of the draw worker, which still
// finishes every hit in post order. A claim the second thread holds is taken back by the draw worker, a stop with a
// claim held returns, a drain called from the second thread returns at once, and with the option off no thread or
// prepared block exists. The conclusions always equal the option-off run's.
// A join the draw worker gave up at its turn is made by its finish before any later hit's join, whoever helps meanwhile.
void testJoinOrder()
{
    constexpr std::uint32_t kHit = 0x8250C768;
    constexpr unsigned      kTwo = 2;

    struct Seen
    {
        std::mutex              mutex;
        std::condition_variable changed;
        unsigned                staged  = 0;
        bool                    holdOne = true, enteredOne = false, holdTwo = true, enteredTwo = false;
        // The hits whose delta was applied, in order: by a join callback or by the finish of a given-up hit.
        std::vector<unsigned> applied;

        void hold(bool& held, bool& entered, std::unique_lock<std::mutex>& lock)
        {
            entered = true;
            changed.notify_all();
            changed.wait_for(lock, 20s, [&]
                             {
                                 return !held;
                             });
        }

        void release(bool& held)
        {
            {
                std::lock_guard lock(mutex);
                held = false;
            }
            changed.notify_all();
        }

        bool waitFor(bool& flag)
        {
            std::unique_lock lock(mutex);
            return changed.wait_for(lock, 20s, [&]
                                    {
                                        return flag;
                                    });
        }
    };

    auto seen                = std::make_shared<Seen>();
    auto memory              = guestMemory();
    auto config              = skipConfig();
    config.splitWorker       = true;
    config.sequencerCapacity = 4096;
    config.drainHelp         = true;
    config.began             = [seen](const NativeDrawSubmission& submission)
    {
        if (submission.caller != kHit)
            return;
        auto& hit = StageNativeDrawHit();
        {
            std::lock_guard lock(seen->mutex);
            hit.begin.depthSurface = ++seen->staged;
        }
        PublishNativeDrawHit();
    };
    config.hitJoin = [seen](NativeDrawHit& hit, NativeDrawHitPrepared&)
    {
        // The second hit's join always throws before applying its delta.
        if (hit.begin.depthSurface == kTwo)
            throw std::runtime_error("fixture join failure before its delta");
        std::lock_guard lock(seen->mutex);
        seen->applied.push_back(hit.begin.depthSurface);
    };
    config.hitPrepare = [](const NativeDrawHit&, const NativeDrawHitPrepared&, NativeDrawHitResult& out)
    {
        out.done = true;
    };
    config.hitBegan = [seen](const NativeDrawSubmission&, NativeDrawHit& hit)
    {
        std::unique_lock lock(seen->mutex);
        const auto*      block = CurrentNativeDrawHitPrepared();
        const auto       id    = hit.begin.depthSurface;
        if (id == 1)
            seen->hold(seen->holdOne, seen->enteredOne, lock);
        if (!block || block->joined)
            return;
        // A hit the join gave up on: its finish applies the delta, here after a hold in which others may help.
        if (id == kTwo)
            seen->hold(seen->holdTwo, seen->enteredTwo, lock);
        seen->applied.push_back(id);
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    const auto root = [&]
    {
        auto ctx = entry(kHit);
        sub_826A39F8(ctx, memory.data());
    };
    const auto helped = [&](std::uint64_t jobs)
    {
        const auto deadline = std::chrono::steady_clock::now() + 20s;
        while (dispatcher.Sequencer().helpJobs < jobs && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        return dispatcher.Sequencer().helpJobs >= jobs;
    };
    root();
    UNSCOPED_INFO("the worker holds the first hit");
    REQUIRE(seen->waitFor(seen->enteredOne));
    for (unsigned i = 0; i < 3; ++i)
        root();
    ScopedThread first([&]
                       {
                           dispatcher.Drain(NativeDrawDrainSite::Resolve);
                       });
    UNSCOPED_INFO("a drain prepared the three hits behind the first");
    REQUIRE(helped(3));
    seen->release(seen->holdOne);
    UNSCOPED_INFO("the worker gave up the second hit's join at its turn and holds the finish");
    REQUIRE(seen->waitFor(seen->enteredTwo));
    root();
    root();
    ScopedThread second([&]
                        {
                            dispatcher.Drain(NativeDrawDrainSite::Resolve);
                        });
    UNSCOPED_INFO("a second drain helped the two hits posted behind the held finish");
    REQUIRE(helped(5));
    seen->release(seen->holdTwo);
    first.join();
    second.join();
    DrainNativeDraws();
    remove();
    UNSCOPED_INFO("the deltas were applied in post order, the second by its finish before any later hit");
    REQUIRE(seen->applied == std::vector<unsigned>{ 1, 2, 3, 4, 5, 6 });
}

void testPrepareWorker()
{
    constexpr std::uint32_t kHit   = 0x8250C768;
    constexpr unsigned      kHits  = 8;
    constexpr auto          kBound = 5s;

    struct Seen
    {
        std::mutex              mutex;
        std::condition_variable changed;
        bool                    holdWorker = false, workerEntered = false;
        // The probe pauses the prepare worker at `pauseAt` in `pauseStage` until released.
        bool     holdHelper = false, helperEntered = false;
        unsigned helperLeft = 0, leftWhenPaused = 0, publishedSeen = 0;
        // The prepare worker pauses inside the join of this hit, which holds the join lock.
        unsigned               holdJoinAt = 0;
        bool                   holdJoin = false, joinEntered = false;
        unsigned               pauseAt    = 0;
        NativeDrawPrepareStage pauseStage = NativeDrawPrepareStage::Prepared;
        // A prepare on a thread other than the draw worker's drains once.
        bool drainInPrepare = false, drained = false;
        bool helperStarted = false, helperExited = false;
        // The draw worker calls RemoveNativeDrawDispatcher at the first hit's begin; what it returned.
        bool                removeAtOne = false;
        std::optional<bool> removed;
        // The probe pauses `claimThread` between its tag change and its cursor advance.
        bool                            holdClaim = false, claimEntered = false;
        std::thread::id                 claimThread;
        std::thread::id                 workerThread, testThread;
        unsigned                        staged = 0, recorded = 0;
        std::vector<unsigned>           joins;
        std::vector<unsigned>           prepares = std::vector<unsigned>(64);
        std::vector<unsigned>           preparedOffWorker;
        std::vector<std::string>        identities, began;
        std::vector<std::uint64_t>      sequences;
        std::vector<const void*>        addresses;
        std::map<unsigned, const void*> addressOf;
        bool                            withBlock = false, withoutBlock = false;
        // A prepare of a hit with an id above 2 takes this long (milliseconds), off the lock; and what the draw worker
        // found prepared above the second hit when it began that hit.
        unsigned prepareDelayMs = 0, aheadAtTwo = 0;

        void hold(bool& held, bool& entered, std::unique_lock<std::mutex>& lock)
        {
            entered = true;
            changed.notify_all();
            changed.wait_for(lock, 10s, [&]
                             {
                                 return !held;
                             });
        }

        void release(bool& held)
        {
            {
                std::lock_guard lock(mutex);
                held = false;
            }
            changed.notify_all();
        }

        bool waitUntil(const std::function<bool()>& done, std::chrono::milliseconds bound = 5000ms)
        {
            std::unique_lock lock(mutex);
            return changed.wait_for(lock, bound, done);
        }
    };

    struct Run
    {
        std::shared_ptr<Seen>    seen = std::make_shared<Seen>();
        NativeDrawSequencerStats stats;
    };

    struct ExitFlag
    {
        std::function<void()> on;

        ~ExitFlag()
        {
            if (on)
                on();
        }
    };

    struct Options
    {
        bool                   worker         = false;
        std::uint32_t          spin           = 0;
        bool                   holdWorker     = true;
        unsigned               pauseAt        = 0;
        NativeDrawPrepareStage pauseStage     = NativeDrawPrepareStage::Prepared;
        bool                   drainInPrepare = false;
        unsigned               holdJoinAt     = 0;
        std::size_t            capacity       = 4096;
        bool                   drains         = false;
        unsigned               prepareDelayMs = 0;
        bool                   removeAtOne    = false;
    };

    auto       memory    = guestMemory();
    const auto configure = [&](const std::shared_ptr<Seen>& seen, const Options& options)
    {
        seen->holdWorker                 = options.holdWorker;
        seen->pauseAt                    = options.pauseAt;
        seen->pauseStage                 = options.pauseStage;
        seen->holdHelper                 = options.pauseAt != 0;
        seen->drainInPrepare             = options.drainInPrepare;
        seen->holdJoinAt                 = options.holdJoinAt;
        seen->prepareDelayMs             = options.prepareDelayMs;
        seen->removeAtOne                = options.removeAtOne;
        seen->holdJoin                   = options.holdJoinAt != 0;
        seen->testThread                 = std::this_thread::get_id();
        auto config                      = skipConfig();
        config.splitWorker               = true;
        config.sequencerCapacity         = options.capacity;
        config.sequencerSpinMicroseconds = options.spin;
        config.prepareWorker             = options.worker;
        config.drainHelp                 = options.drains;
        config.began                     = [seen](const NativeDrawSubmission& submission)
        {
            if (submission.caller != kHit)
                return;
            auto& hit = StageNativeDrawHit();
            {
                std::lock_guard lock(seen->mutex);
                hit.begin.depthSurface = ++seen->staged;
            }
            hit.block.constants[0] = std::uint8_t(hit.begin.depthSurface * 5 + 1);
            PublishNativeDrawHit();
        };
        config.sequencerStarted = [seen]
        {
            std::lock_guard lock(seen->mutex);
            seen->workerThread = std::this_thread::get_id();
        };
        config.hitJoin = [seen](NativeDrawHit& hit, NativeDrawHitPrepared&)
        {
            std::unique_lock lock(seen->mutex);
            seen->joins.push_back(hit.begin.depthSurface);
            if (seen->holdJoinAt == hit.begin.depthSurface && std::this_thread::get_id() != seen->workerThread && seen->holdJoin)
                seen->hold(seen->holdJoin, seen->joinEntered, lock);
        };
        config.hitPrepare = [seen](const NativeDrawHit& hit, const NativeDrawHitPrepared&, NativeDrawHitResult& out)
        {
            const auto id    = hit.begin.depthSurface;
            bool       drain = false;
            {
                std::lock_guard lock(seen->mutex);
                ++seen->prepares.at(id);
                if (std::this_thread::get_id() != seen->workerThread)
                    seen->preparedOffWorker.push_back(id);
                if (seen->drainInPrepare && !seen->drained && std::this_thread::get_id() != seen->workerThread && std::this_thread::get_id() != seen->testThread)
                    drain = true;
            }
            if (id > 2 && seen->prepareDelayMs)
                std::this_thread::sleep_for(std::chrono::milliseconds(seen->prepareDelayMs));
            if (drain)
            {
                // Returns at once on the prepare worker; waiting for the draw worker here would deadlock.
                DrainNativeDraws();
                {
                    std::lock_guard lock(seen->mutex);
                    seen->drained = true;
                }
                seen->changed.notify_all();
            }
            out.detail = std::format("prepared {}", id);
            out.done   = true;
        };
        config.hitBegan = [seen](const NativeDrawSubmission&, NativeDrawHit& hit)
        {
            if (seen->removeAtOne && hit.begin.depthSurface == 1)
            {
                // From the draw worker, as from a hook: the dispatcher is withdrawn and the call returns false.
                const bool removed = RemoveNativeDrawDispatcher(0ms);
                {
                    std::lock_guard lock(seen->mutex);
                    seen->removed = removed;
                }
                seen->changed.notify_all();
            }
            std::unique_lock lock(seen->mutex);
            auto* const      block                         = CurrentNativeDrawHitPrepared();
            (block ? seen->withBlock : seen->withoutBlock) = true;
            const NativeDrawHitResult none;
            const auto&               result = block ? block->Answer() : none;
            seen->began.push_back(std::format("{} done={} detail={}", hit.begin.depthSurface, result.done, result.detail));
            if (hit.begin.depthSurface == 2)
                for (unsigned id = 3; id < seen->prepares.size(); ++id)
                    seen->aheadAtTwo += seen->prepares[id] > 0;
            if (hit.begin.depthSurface == 1 && seen->holdWorker)
                seen->hold(seen->holdWorker, seen->workerEntered, lock);
        };
        config.hitRecorded = [seen](const NativeDrawSubmission& submission, NativeDrawHit& hit, std::optional<NativeDrawReason> verdict)
        {
            {
                std::lock_guard lock(seen->mutex);
                seen->identities.push_back(std::format("id={} payload={} verdict={} sequence={}", hit.begin.depthSurface, hit.block.constants[0], verdict ? int(*verdict) : -1, submission.sequence));
                seen->sequences.push_back(submission.sequence);
                seen->addresses.push_back(&hit);
                seen->addressOf[hit.begin.depthSurface] = &hit;
                ++seen->recorded;
            }
            seen->changed.notify_all();
        };
        config.prepareWorkerStarted = [seen]
        {
            static thread_local ExitFlag exited;
            exited.on = [seen]
            {
                {
                    std::lock_guard lock(seen->mutex);
                    seen->helperExited = true;
                }
                seen->changed.notify_all();
            };
            {
                std::lock_guard lock(seen->mutex);
                seen->helperStarted = true;
            }
        };
        config.prepareWorkerProbe = [seen](NativeDrawPrepareStage stage, NativeDrawHit* hit)
        {
            std::unique_lock lock(seen->mutex);
            if (stage == NativeDrawPrepareStage::Claiming)
            {
                if (seen->holdClaim && std::this_thread::get_id() == seen->claimThread)
                    seen->hold(seen->holdClaim, seen->claimEntered, lock);
                return;
            }
            if (stage == NativeDrawPrepareStage::Left)
            {
                ++seen->helperLeft;
                seen->changed.notify_all();
                return;
            }
            if (stage == NativeDrawPrepareStage::Published)
            {
                // The publish was the last write: the prepare worker is paused with no claim on any hit.
                ++seen->publishedSeen;
                if (seen->pauseStage == NativeDrawPrepareStage::Published && seen->pauseAt == seen->publishedSeen && seen->holdHelper)
                {
                    seen->leftWhenPaused = seen->helperLeft;
                    seen->hold(seen->holdHelper, seen->helperEntered, lock);
                }
                return;
            }
            if (seen->pauseAt && stage == seen->pauseStage && hit->begin.depthSurface == seen->pauseAt && seen->holdHelper)
            {
                seen->leftWhenPaused = seen->helperLeft;
                seen->hold(seen->holdHelper, seen->helperEntered, lock);
            }
        };
        return config;
    };

    // Posts `count` hits, the first of which holds the draw worker when asked to.
    const auto post = [&](const std::shared_ptr<Seen>& seen, unsigned count)
    {
        for (unsigned i = 0; i < count; ++i)
        {
            auto ctx = entry(kHit);
            sub_826A39F8(ctx, memory.data());
            if (i == 0 && seen->holdWorker)
            {
                UNSCOPED_INFO("the draw worker holds the first hit");
                REQUIRE(seen->waitUntil([&]
                                        {
                                            return seen->workerEntered;
                                        }));
            }
        }
    };

    // The option-off run: no thread, no prepared block, and the conclusions the others must equal.
    const auto off = [&]
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = false, .spin = 0, .holdWorker = false }));
            install(dispatcher);
            post(seen, kHits);
            DrainNativeDraws();
            remove();
            out.stats = dispatcher.Sequencer();
        }
        return out;
    }();
    UNSCOPED_INFO("with the option off no thread is made, no hit has a prepared block and no counter moves");
    REQUIRE((!off.seen->helperStarted && off.seen->withoutBlock && !off.seen->withBlock && !off.stats.prepareOn && off.stats.prepareJobs == 0));
    REQUIRE((off.seen->joins.empty() && off.seen->identities.size() == kHits && std::ranges::is_sorted(off.seen->sequences)));

    // 1: the prepare worker joins and prepares queued hits while the draw worker is held at the first.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true }));
            install(dispatcher);
            post(seen, kHits);
            UNSCOPED_INFO("the prepare worker prepared every queued hit behind the held one");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return std::ranges::count(seen->prepares, 1U) >= kHits - 1;
                                    }));
            const auto before = dispatcher.Sequencer();
            REQUIRE((before.prepareOn && before.prepareJobs > 0));
            {
                std::lock_guard lock(seen->mutex);
                UNSCOPED_INFO("the queued hits were joined in post order before the draw worker moved");
                for (unsigned i = 0; i < seen->joins.size(); ++i)
                    REQUIRE(seen->joins[i] == i + 1);
                REQUIRE(seen->joins.size() >= kHits - 1);
                REQUIRE(!seen->preparedOffWorker.empty());
            }
            seen->release(seen->holdWorker);
            DrainNativeDraws();
            remove();
            out.stats = dispatcher.Sequencer();
        }
        UNSCOPED_INFO("the conclusions, their payloads and numbers are the option-off run's");
        REQUIRE(seen->identities == off.seen->identities);
        UNSCOPED_INFO("every hit was joined once in post order and prepared once, and again by the draw worker for each steal");
        REQUIRE((seen->joins.size() == kHits && std::accumulate(seen->prepares.begin(), seen->prepares.end(), 0U) == kHits + out.stats.prepareSteals));
        for (unsigned i = 0; i < kHits; ++i)
        {
            REQUIRE(seen->joins[i] == i + 1);
            const auto want = std::format("{} done=true detail=prepared {}", i + 1, i + 1);
            UNSCOPED_INFO(seen->began[i] + " against " + want);
            REQUIRE(seen->began[i] == want);
        }
        REQUIRE((out.stats.prepareOn && out.stats.prepareJobs > 0 && out.stats.prepareJobs <= kHits));
    }

    // 1b: the prepare worker is asleep while the draw worker is inside its first job; the posts that follow wake it
    // from the posting side, so it prepares them without waiting for that job.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true }));
            install(dispatcher);
            post(seen, 1);
            // Past the prepare worker's polling, which lasts one spin length, so it sleeps.
            std::this_thread::sleep_for(50ms);
            for (unsigned i = 1; i < kHits; ++i)
                post(seen, 1);
            UNSCOPED_INFO("the sleeping prepare worker was woken by the posts and prepared the queued hits behind the held one");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return std::ranges::count(seen->prepares, 1U) >= kHits - 1;
                                    }));
            REQUIRE(dispatcher.Sequencer().prepareWakes >= 1);
            seen->release(seen->holdWorker);
            DrainNativeDraws();
            remove();
        }
        REQUIRE(seen->identities == off.seen->identities);
    }

    // 2: a claim held by a paused prepare worker is taken back; the draw worker finishes every hit in order. Also with
    // the third hit numbered 2^32, whose low 32 bits are zero.
    for (const std::uint64_t start : { std::uint64_t{ 0 }, (std::uint64_t{ 1 } << 32) - 3 })
    {
        Run  out;
        auto seen = out.seen;
        {
            SetNativeDrawHelpIndexStartForTest(start);
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .pauseAt = 3, .pauseStage = NativeDrawPrepareStage::Prepared }));
            install(dispatcher);
            post(seen, kHits);
            UNSCOPED_INFO("the prepare worker holds the third hit's claim after preparing it");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperEntered;
                                    }));
            seen->release(seen->holdWorker);
            UNSCOPED_INFO("the draw worker takes the hit back and finishes every hit within the bound");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->recorded == kHits;
                                    },
                                    2000ms));
            REQUIRE(seen->identities == off.seen->identities);
            {
                // The taken-back hit may still be read by the paused prepare worker, so the draw worker has not pooled it.
                std::vector<std::unique_ptr<NativeDrawHit>> pooled;
                bool                                        held = true;
                for (unsigned i = 0; i < kHits - 1; ++i)
                {
                    pooled.push_back(AcquireNativeDrawHit());
                    held = held && pooled.back().get() != seen->addressOf[3];
                }
                UNSCOPED_INFO("the third hit is not in the pool while the prepare worker holds its claim");
                REQUIRE(held);
                for (auto& hit : pooled)
                    ReleaseNativeDrawHit(std::move(hit));
            }
            seen->release(seen->holdHelper);
            UNSCOPED_INFO("the resumed prepare worker finds its publish refused and drops its result");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperLeft > seen->leftWhenPaused;
                                    }));
            {
                // The hit was handed to the prepare worker to release: it leaves it in its slot, never taking the pool lock.
                std::vector<std::unique_ptr<NativeDrawHit>> pooled;
                bool                                        found = false;
                for (unsigned i = 0; i < kHits - 1; ++i)
                {
                    pooled.push_back(AcquireNativeDrawHit());
                    found = found || pooled.back().get() == seen->addressOf[3];
                }
                UNSCOPED_INFO("the hit the prepare worker was handed is not in the pool it would have released it to");
                REQUIRE(!found);
                for (auto& hit : pooled)
                    ReleaseNativeDrawHit(std::move(hit));
            }
            DrainNativeDraws();
            out.stats = dispatcher.Sequencer();
            remove();
        }
        REQUIRE(out.stats.prepareSteals == 1);
        UNSCOPED_INFO("every hit was prepared once by the one that published or took it, and the third by both");
        REQUIRE((seen->prepares[3] == 2 && std::ranges::count(seen->prepares, 1U) == kHits - 1));
        // Every hit is back in the pool, the stolen one released by the prepare worker that held it.
        std::vector<std::unique_ptr<NativeDrawHit>> pooled;
        std::vector<const void*>                    got;
        for (unsigned i = 0; i < kHits; ++i)
        {
            pooled.push_back(AcquireNativeDrawHit());
            got.push_back(pooled.back().get());
        }
        auto want = seen->addresses;
        std::ranges::sort(want);
        std::ranges::sort(got);
        UNSCOPED_INFO("the hit pool closes: the posted hits are the ones it hands out again");
        REQUIRE(want == got);
        for (auto& hit : pooled)
            ReleaseNativeDrawHit(std::move(hit));
    }

    // 2b: a prepare worker paused right after publishing, and one paused inside a join, which holds the join lock.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .pauseAt = 1, .pauseStage = NativeDrawPrepareStage::Published }));
            install(dispatcher);
            post(seen, kHits);
            UNSCOPED_INFO("the prepare worker is paused after publishing its first hit");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperEntered;
                                    }));
            seen->release(seen->holdWorker);
            UNSCOPED_INFO("the draw worker finishes every hit without waiting for it");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->recorded == kHits;
                                    },
                                    2000ms));
            REQUIRE(seen->identities == off.seen->identities);
            seen->release(seen->holdHelper);
            DrainNativeDraws();
            remove();
        }
    }
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .holdJoinAt = 2 }));
            install(dispatcher);
            post(seen, kHits);
            UNSCOPED_INFO("the prepare worker is paused inside the join of the second hit");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->joinEntered;
                                    }));
            seen->release(seen->holdWorker);
            UNSCOPED_INFO("the draw worker needs that join, waits on the join lock and counts the wait");
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (dispatcher.Sequencer().prepareJoinWaits == 0 && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
            REQUIRE(dispatcher.Sequencer().prepareJoinWaits >= 1);
            {
                std::lock_guard lock(seen->mutex);
                REQUIRE(seen->recorded <= 1);
            }
            seen->release(seen->holdJoin);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->recorded == kHits;
                                    }));
            REQUIRE(seen->identities == off.seen->identities);
            DrainNativeDraws();
            remove();
        }
    }

    // 3: a removal while the prepare worker holds a claim: the draw worker needs nothing from it, but the removal
    // is not complete until the prepare worker has left, so the dispatcher cannot be destroyed under its read.
    {
        Run  out;
        auto seen       = out.seen;
        auto dispatcher = std::make_unique<ScopedDispatcher>(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .pauseAt = 2, .pauseStage = NativeDrawPrepareStage::Claimed }));
        install(*dispatcher);
        post(seen, kHits);
        UNSCOPED_INFO("the prepare worker holds the second hit's claim");
        REQUIRE(seen->waitUntil([&]
                                {
                                    return seen->helperEntered;
                                }));
        seen->release(seen->holdWorker);
        UNSCOPED_INFO("every hit concludes without the prepare worker");
        REQUIRE(seen->waitUntil([&]
                                {
                                    return seen->recorded == kHits;
                                },
                                2000ms));
        UNSCOPED_INFO("the timed removal does not finish while the prepare worker is paused, and says so by its result");
        const auto started = std::chrono::steady_clock::now();
        REQUIRE(!RemoveNativeDrawDispatcher(200ms));
        REQUIRE(std::chrono::steady_clock::now() - started < 3s);
        {
            std::lock_guard lock(seen->mutex);
            REQUIRE(!seen->helperExited);
        }
        seen->release(seen->holdHelper);
        UNSCOPED_INFO("a later removal finishes once it has left, and the prepare worker has exited by then");
        REQUIRE(RemoveNativeDrawDispatcher(5s));
        installedByTest = nullptr;
        REQUIRE(seen->waitUntil([&]
                                {
                                    return seen->helperExited;
                                }));
        std::atomic<bool> destroyed{ false };
        ScopedThread      destroyer([&]
                                    {
                                   dispatcher.reset();
                                   destroyed = true;
                                    });
        const auto        deadline = std::chrono::steady_clock::now() + kBound;
        while (!destroyed.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        UNSCOPED_INFO("the destructor returns within the bound");
        REQUIRE(destroyed.load());
        destroyer.join();
        UNSCOPED_INFO("the prepare worker had claimed a hit, and every hit concluded once in order");
        REQUIRE((seen->helperEntered && seen->helperExited));
        REQUIRE((seen->identities == off.seen->identities && std::ranges::is_sorted(seen->sequences)));
    }

    // 3b: the prepare worker cannot be created; the draw worker runs on without it and prepares every hit.
    {
        Run  out;
        auto seen = out.seen;
        {
            SetNativeDrawHelperCreateFailForTest(true);
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = false }));
            SetNativeDrawHelperCreateFailForTest(false);
            install(dispatcher);
            post(seen, kHits);
            DrainNativeDraws();
            UNSCOPED_INFO("no prepare worker ran, and the hits concluded as without the option");
            REQUIRE((!dispatcher.Sequencer().prepareOn && !seen->helperStarted));
            REQUIRE(seen->identities == off.seen->identities);
            remove();
        }
    }

    // 3d: a draw thread that cannot start leaves the supply closed.
    {
        Run  out;
        auto seen = out.seen;
        SetNativeDrawWorkerCreateFailForTest(true);
        const auto config = configure(seen, { .worker = true, .spin = 1000, .holdWorker = false });
        REQUIRE_THROWS(ScopedDispatcher(config));
        SetNativeDrawWorkerCreateFailForTest(false);
        UNSCOPED_INFO("the failed construction opened no supply");
        REQUIRE(!rerevved::gpu::NativeConstantFileSupplyOpen());
    }

    // 3c: a stolen hit still read by the prepare worker keeps its slot through the ring's wraparound: posts that
    // would reuse it are declined and conclude inline, and the ring takes posts again once the prepare worker leaves.
    {
        constexpr unsigned kFirst = 4, kLater = 15;
        Run                out;
        auto               seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .pauseAt = 2, .pauseStage = NativeDrawPrepareStage::Prepared, .capacity = 4 }));
            install(dispatcher);
            post(seen, kFirst);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperEntered;
                                    }));
            seen->release(seen->holdWorker);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->recorded == kFirst;
                                    },
                                    2000ms));
            // Ring of 16 slots: the hit with index 2 holds its slot until the prepare worker leaves.
            for (unsigned i = 0; i < kLater; ++i)
            {
                post(seen, 1);
                DrainNativeDraws();
            }
            UNSCOPED_INFO("every hit concluded in order, those that could not take the held slot inline");
            REQUIRE((seen->recorded == kFirst + kLater && std::ranges::is_sorted(seen->sequences)));
            const auto held = dispatcher.Sequencer().posted;
            UNSCOPED_INFO("the posts after the ring came round to the held slot were declined");
            REQUIRE(held < kFirst + kLater);
            seen->release(seen->holdHelper);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperLeft > seen->leftWhenPaused;
                                    }));
            post(seen, 1);
            DrainNativeDraws();
            UNSCOPED_INFO("once the prepare worker has left, the slot takes a post again");
            REQUIRE((dispatcher.Sequencer().posted == held + 1 && seen->recorded == kFirst + kLater + 1));
            remove();
        }
    }

    // 5: the prepare worker holds the second hit's claim while six hits wait raw behind it, each slow to prepare:
    // the draw worker takes the held hit back one spin length after it saw it held, having made at most one further
    // claim after the timer expired, and not the whole backlog first.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .pauseAt = 2, .pauseStage = NativeDrawPrepareStage::Claimed, .prepareDelayMs = 40 }));
            install(dispatcher);
            post(seen, 2);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperEntered;
                                    }));
            post(seen, kHits - 2);
            seen->release(seen->holdWorker);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->recorded == kHits;
                                    },
                                    10s));
            {
                std::lock_guard lock(seen->mutex);
                UNSCOPED_INFO(std::format("the draw worker had prepared {} of the six later hits when it began the held one", seen->aheadAtTwo));
                REQUIRE(seen->aheadAtTwo <= 1);
            }
            REQUIRE(seen->identities == off.seen->identities);
            seen->release(seen->holdHelper);
            DrainNativeDraws();
            remove();
        }
    }

    // 6: a removal that returns for want of time still stops the prepare worker: it ends with the draw worker still
    // held and nobody calling again.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true }));
            install(dispatcher);
            post(seen, kHits);
            UNSCOPED_INFO("the jobs cannot drain in time while the draw worker is held");
            REQUIRE(!RemoveNativeDrawDispatcher(150ms));
            UNSCOPED_INFO("and the prepare worker has been told to stop and exits");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperExited;
                                    },
                                    3000ms));
            seen->release(seen->holdWorker);
            REQUIRE(RemoveNativeDrawDispatcher(5s));
            installedByTest = nullptr;
            REQUIRE(seen->identities.size() == kHits);
        }
    }

    // 6b: a removal from the draw worker returns false at once, and the prepare worker has been told to stop all the same.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = false, .removeAtOne = true }));
            install(dispatcher);
            post(seen, 1);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->removed.has_value();
                                    }));
            UNSCOPED_INFO("the removal from the draw worker returned false, and the prepare worker exits");
            REQUIRE(!*seen->removed);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperExited;
                                    },
                                    3000ms));
            REQUIRE(RemoveNativeDrawDispatcher(5s));
            installedByTest = nullptr;
        }
    }

    // 7: a timed drain does not stop the prepare worker, however many threads call it at once; a removal does.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = false }));
            install(dispatcher);
            post(seen, kHits);
            std::vector<ScopedThread> callers;
            std::atomic<unsigned>     timedOut{ 0 };
            for (unsigned i = 0; i < 4; ++i)
                callers.emplace_back([&]
                                     {
                                         for (unsigned round = 0; round < 25; ++round)
                                             if (!dispatcher.Drain(std::chrono::steady_clock::now() + 5s))
                                                 ++timedOut;
                                     });
            for (auto& caller : callers)
                caller.join();
            std::this_thread::sleep_for(150ms);
            UNSCOPED_INFO("every timed drain returned in time and the prepare worker is still running");
            REQUIRE(timedOut == 0);
            {
                std::lock_guard lock(seen->mutex);
                REQUIRE(!seen->helperExited);
            }
            post(seen, 1);
            DrainNativeDraws();
            remove();
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperExited;
                                    }));
        }
    }

    // 7b: two threads in the stop-and-join call at once both return true, and the prepare worker is joined once.
    for (unsigned round = 0; round < 10; ++round)
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = false }));
            install(dispatcher);
            post(seen, kHits);
            std::atomic<unsigned>     stopped{ 0 };
            std::vector<ScopedThread> callers;
            std::latch                together(2);
            for (unsigned i = 0; i < 2; ++i)
                callers.emplace_back([&]
                                     {
                                         together.arrive_and_wait();
                                         if (dispatcher.DrainForRemoval(std::chrono::steady_clock::now() + 5s))
                                             ++stopped;
                                     });
            for (auto& caller : callers)
                caller.join();
            UNSCOPED_INFO("both callers returned true and the prepare worker exited");
            REQUIRE(stopped == 2);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperExited;
                                    }));
            remove();
        }
    }

    // 7c: a timed removal returns while another thread holds the supply lock, and the supply closes once it is free.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = false }));
            install(dispatcher);
            post(seen, kHits);
            std::latch   held(1), release(1);
            ScopedThread holder([&]
                                {
                                    std::lock_guard lock(rerevved::gpu::NativeConstantFileSupplyMutexForTest());
                                    held.count_down();
                                    release.wait();
                                });
            held.wait();
            std::atomic<bool> done{ false };
            ScopedThread      remover([&]
                                      {
                                     dispatcher.DrainForRemoval(std::chrono::steady_clock::now() + 5s);
                                     done = true;
                                      });
            // The event is the removal's return; the bound only keeps a broken run from hanging.
            const auto until = std::chrono::steady_clock::now() + 20s;
            while (!done && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(1ms);
            const bool returned = done;
            release.count_down();
            holder.join();
            remover.join();
            UNSCOPED_INFO("the removal returned without waiting for the held supply lock");
            REQUIRE(returned);
            UNSCOPED_INFO("the close it could not make took effect with the next holder of the lock");
            REQUIRE(!rerevved::gpu::NativeConstantFileSupplyOpen());
            remove();
        }
    }

    // 7d: a close that missed the lock while a thread held it takes effect as that thread unlocks, with nothing
    // else touching the supply; read through the accessor that applies no pending close.
    {
        REQUIRE(rerevved::gpu::NativeConstantFileSupplyOpenCountRawForTest() == 0);
        rerevved::gpu::OpenNativeConstantFileSupply();
        REQUIRE(rerevved::gpu::NativeConstantFileSupplyOpenCountRawForTest() == 1);
        rerevved::gpu::NativeConstantFileSupplyHoldForTest(
            [](void*)
            {
                ScopedThread closer([]
                                    {
                                        rerevved::gpu::CloseNativeConstantFileSupply();
                                    });
            },
            nullptr);
        UNSCOPED_INFO("the holder applied the close it saw pending as it unlocked");
        REQUIRE(rerevved::gpu::NativeConstantFileSupplyOpenCountRawForTest() == 0);
    }

    // 8: a timed drain at a resolve does not help: with the prepare worker paused inside a join it returns by its
    // deadline, not when the join lock frees.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .holdJoinAt = 2, .drains = true }));
            install(dispatcher);
            post(seen, kHits);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->joinEntered;
                                    }));
            const auto started = std::chrono::steady_clock::now();
            const bool drained = dispatcher.Drain(started + 300ms, NativeDrawDrainSite::Resolve);
            const auto taken   = std::chrono::steady_clock::now() - started;
            UNSCOPED_INFO("the drain gave up at its deadline, the jobs being held, and did not wait for the join lock");
            REQUIRE(!drained);
            REQUIRE(taken < 3s);
            seen->release(seen->holdJoin);
            seen->release(seen->holdWorker);
            DrainNativeDraws();
            remove();
        }
    }

    // 9: with the claimant of the only raw hit between its tag change and its cursor advance, the prepare worker
    // backs off, not a tight loop of claims that find nothing.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .pauseAt = 2, .pauseStage = NativeDrawPrepareStage::Claimed, .drains = true }));
            install(dispatcher);
            post(seen, 2);
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->helperEntered;
                                    }));
            post(seen, 1);
            seen->holdClaim = true;
            ScopedThread drainer([&]
                                 {
                                     {
                                         std::lock_guard lock(seen->mutex);
                                         seen->claimThread = std::this_thread::get_id();
                                     }
                                     dispatcher.Drain(NativeDrawDrainSite::Resolve);
                                 });
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->claimEntered;
                                    }));
            seen->release(seen->holdHelper);
            std::this_thread::sleep_for(50ms);
            const auto before = dispatcher.Sequencer().prepareIdleClaims;
            std::this_thread::sleep_for(250ms);
            const auto after = dispatcher.Sequencer().prepareIdleClaims;
            // Its back-off allows a few hundred passes, also when it was descheduled before the sample; a loop without
            // one makes millions.
            UNSCOPED_INFO(std::format("the prepare worker made {} claim passes that found nothing in 250 ms", after - before));
            REQUIRE(after - before < 4096);
            seen->release(seen->holdClaim);
            seen->release(seen->holdWorker);
            drainer.join();
            DrainNativeDraws();
            remove();
        }
    }

    // 4: a drain called from the prepare worker's prepare returns at once.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = true, .spin = 1000, .holdWorker = true, .drainInPrepare = true }));
            install(dispatcher);
            post(seen, kHits);
            UNSCOPED_INFO("the prepare worker's drain returned while the draw worker was held");
            REQUIRE(seen->waitUntil([&]
                                    {
                                        return seen->drained;
                                    }));
            seen->release(seen->holdWorker);
            DrainNativeDraws();
            remove();
        }
        REQUIRE(seen->identities == off.seen->identities);
    }

    // 4b: a drain called from a resolve drain's prepare returns at once as well.
    {
        Run  out;
        auto seen = out.seen;
        {
            ScopedDispatcher dispatcher(configure(seen, { .worker = false, .holdWorker = true, .drainInPrepare = true, .drains = true }));
            install(dispatcher);
            post(seen, kHits);
            ScopedThread drainer([&]
                                 {
                                     dispatcher.Drain(NativeDrawDrainSite::Resolve);
                                 });
            const bool   drained = seen->waitUntil([&]
                                                   {
                                                     return seen->drained;
                                                   });
            seen->release(seen->holdWorker);
            drainer.join();
            UNSCOPED_INFO("the resolve drain's prepare drained and returned while the draw worker was held");
            REQUIRE(drained);
            DrainNativeDraws();
            remove();
        }
        REQUIRE(seen->identities == off.seen->identities);
    }
}

void testSequencerRemoval()
{
    constexpr std::uint32_t kDeferred = 0x8250C768;
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    entered = false, release = false;
    std::optional<bool>     fromWorker;
    auto                    config = skipConfig();
    config.sequenced               = true;
    config.defer                   = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
    {
        return std::make_shared<int>(1);
    };
    config.began = [&](const NativeDrawSubmission&)
    {
        std::unique_lock lock(mutex);
        if (!fromWorker)
        {
            lock.unlock();
            const bool removed = RemoveNativeDrawDispatcher(1s);
            lock.lock();
            fromWorker = removed;
            return;
        }
        entered = true;
        changed.notify_all();
        changed.wait(lock, [&]
                     {
                         return release;
                     });
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    auto memory = guestMemory();
    auto ctx    = entry(kDeferred);
    sub_826A39F8(ctx, memory.data());
    // Withdrawn by its own callback, so drained here rather than through the hooks.
    dispatcher.Drain();
    {
        std::lock_guard lock(mutex);
        UNSCOPED_INFO("a removal from a sequencer callback withdraws and returns false");
        REQUIRE(fromWorker == false);
    }
    remove();

    // A sequencer still running a root at the deadline keeps the removal open.
    install(dispatcher);
    ctx = entry(kDeferred);
    sub_826A39F8(ctx, memory.data());
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&]
                     {
                         return entered;
                     });
    }
    const auto started = std::chrono::steady_clock::now();
    UNSCOPED_INFO("a removal times out while the sequencer runs a root");
    REQUIRE((!RemoveNativeDrawDispatcher(50ms) && std::chrono::steady_clock::now() - started < 1s));
    UNSCOPED_INFO("the withdrawn dispatcher awaits a later removal");
    REQUIRE(!InstallNativeDrawDispatcher(dispatcher));
    {
        std::lock_guard lock(mutex);
        release = true;
    }
    changed.notify_all();
    remove();
    UNSCOPED_INFO("both deferred roots concluded");
    REQUIRE(dispatcher.Sequencer().ran == 2);
}

void testNestingMismatch()
{
    ScopedDispatcher dispatcher(skipConfig());
    install(dispatcher);
    auto memory = guestMemory();
    for (const int children : { 0, 2 })
    {
        outerChildren = children;
        auto ctx      = entry(0x82303E90);
        sub_826A3568(ctx, memory.data());
    }
    outerChildren = 1;
    // A child entered from its outer call site without an observed outer.
    auto ctx = entry(kIndexedUpLowererReturn);
    sub_826A3048(ctx, memory.data());
    ctx = entry(kNonindexedSinkReturn);
    sub_826A2B58(ctx, memory.data());
    // A draw hook nested under a hook with no static child.
    boundNests = true;
    ctx        = entry(0x8250C768);
    sub_826A39F8(ctx, memory.data());
    boundNests = false;
    remove();
    const auto counters = dispatcher.CurrentFrame();
    UNSCOPED_INFO("missing, repeated, orphan and unexpected children are nesting mismatches");
    REQUIRE((counters.attempted == 5 && counters.nested == 3 &&
             reasonCount(counters.skipped, NativeDrawReason::NestingMismatch) == 5));
}

void testStrictMode()
{
    std::vector<NativeDrawFailure> failures;
    NativeDrawDispatchConfig       config;
    config.read   = readFixture;
    config.failed = [&](const NativeDrawFailure& failure)
    {
        failures.push_back(failure);
    };
    NativeDrawDispatcher* self = nullptr;
    // A later recorder supplies this decision; here only the indexed-UP family
    // is admitted. Reading the dispatcher proves admission runs outside its lock.
    config.admit = [&](const NativeDrawSubmission& submission) -> std::optional<NativeDrawReason>
    {
        (void)self->CurrentFrame();
        if (submission.hook == NativeDrawHook::IndexedUp)
            return std::nullopt;
        return NativeDrawReason::NoNativeRoute;
    };
    ScopedDispatcher dispatcher(std::move(config));
    self = &dispatcher;
    requireSameAbi(NativeDrawHook::IndexedUp, 0x82303E90, dispatcher, "admitted draw keeps Original effects");
    requireSameAbi(NativeDrawHook::IndexedBuffer, 0x8250C768, dispatcher, "strict rejection keeps Original effects");
    requireSameAbi(NativeDrawHook::NonindexedUp, 0x82304258, dispatcher, "strict mode after failure keeps Original effects");
    const auto counters = dispatcher.CurrentFrame();
    UNSCOPED_INFO("strict mode rejects rather than skips");
    REQUIRE((counters.attempted == 3 && counters.admitted == 1 &&
             reasonCount(counters.rejected, NativeDrawReason::NoNativeRoute) == 2 &&
             reasonCount(counters.skipped, NativeDrawReason::NoNativeRoute) == 0));
    UNSCOPED_INFO("strict mode reports the first unsupported submission once");
    REQUIRE((failures.size() == 1 && failures[0].submission.hook == NativeDrawHook::IndexedBuffer &&
             dispatcher.Failure() && dispatcher.Failure()->submission.caller == 0x8250C768));

    ScopedDispatcher unreadable(skipConfig());
    install(unreadable);
    auto memory = guestMemory();
    auto ctx    = entry(0x8250C768);
    ctx.r3.u64  = kGuestBytes - 0x100;
    sub_826A39F8(ctx, memory.data());
    remove();
    UNSCOPED_INFO("an unreadable graphics state is a distinct reason");
    REQUIRE(reasonCount(unreadable.CurrentFrame().skipped, NativeDrawReason::StateUnreadable) == 1);

    // A throwing admitter is a dispatch failure: counted in skip mode, never raised.
    auto throwing  = skipConfig();
    throwing.admit = [](const NativeDrawSubmission&) -> std::optional<NativeDrawReason>
    {
        throw std::runtime_error("fixture admitter");
    };
    ScopedDispatcher failing(std::move(throwing));
    requireSameAbi(NativeDrawHook::IndexedBuffer, 0x8250C768, failing, "a throwing admitter keeps Original effects");
    UNSCOPED_INFO("dispatch failures have their own reason and do not fail skip mode");
    REQUIRE((reasonCount(failing.CurrentFrame().skipped, NativeDrawReason::DispatchFailure) == 1 && !failing.Failure()));
}

void testThreads()
{
    using Identity = std::tuple<NativeDrawHook, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>;
    std::mutex         identitiesMutex;
    std::set<Identity> identities;
    auto               config = skipConfig();
    config.recorded           = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
    {
        std::lock_guard lock(identitiesMutex);
        identities.emplace(submission.hook, submission.caller, submission.vertexShader, submission.pixelShader, submission.declaration);
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    constexpr int            kThreads = 4, kRounds = 300;
    std::barrier<>           insideOuters(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back([t, &insideOuters]
                             {
                                 auto memory = guestMemory(0x2000 + t * 0x10);
                                 for (int i = 0; i < kRounds; ++i)
                                 {
                                     // Every thread is inside an outer when its child passes the barrier.
                                     childBarrier = &insideOuters;
                                     auto ctx     = entry(0x82303E90);
                                     sub_826A3568(ctx, memory.data());
                                     ctx = entry(0x82304258);
                                     sub_826A3000(ctx, memory.data());
                                     childBarrier = nullptr;
                                     ctx          = entry(0x82510BFC);
                                     sub_826A3048(ctx, memory.data());
                                     commit(memory.data());
                                 }
                             });
    for (auto& thread : threads)
        thread.join();
    remove();
    const auto totals = dispatcher.Totals();
    UNSCOPED_INFO("concurrent guest threads never attach children across threads");
    REQUIRE((totals.attempted == kThreads * 3 * kRounds && totals.nested == kThreads * 2 * kRounds &&
             reasonCount(totals.skipped, NativeDrawReason::NestingMismatch) == 0));
    UNSCOPED_INFO("each thread's shader identity is retained");
    REQUIRE(identities.size() == kThreads * 3);
}

void testRemovalWaitsForInFlight()
{
    UNSCOPED_INFO("removal with nothing installed succeeds");
    REQUIRE(RemoveNativeDrawDispatcher(0ms));
    auto dispatcher = std::make_unique<ScopedDispatcher>(skipConfig());
    install(*dispatcher);
    std::latch entered(1), release(1);
    outerEntered = &entered;
    outerRelease = &release;
    std::thread drawer([]
                       {
                           auto memory = guestMemory();
                           auto ctx    = entry(0x82303E90);
                           sub_826A3568(ctx, memory.data());
                       });
    entered.wait();
    outerEntered = nullptr;
    UNSCOPED_INFO("removal times out while a root is in flight");
    REQUIRE(!RemoveNativeDrawDispatcher(20ms));
    std::atomic<bool> removed{ false }, succeeded{ false };
    std::thread       remover([&]
                              {
                            succeeded = RemoveNativeDrawDispatcher(10s);
                            removed   = true;
                              });
    std::this_thread::sleep_for(50ms);
    UNSCOPED_INFO("removal waits for the in-flight root");
    REQUIRE(!removed);
    // The outer now calls its child after the dispatcher was withdrawn.
    release.count_down();
    drawer.join();
    remover.join();
    outerRelease = nullptr;
    UNSCOPED_INFO("removal completes once the root returns");
    REQUIRE(succeeded);
    const auto counters = dispatcher->CurrentFrame();
    UNSCOPED_INFO("a child entered after removal still folds into its root");
    REQUIRE((counters.attempted == 1 && counters.nested == 1 &&
             reasonCount(counters.skipped, NativeDrawReason::NestingMismatch) == 0));
    dispatcher.reset();
}

void testStaleRoot()
{
    ScopedDispatcher dispatcher(skipConfig());
    install(dispatcher);
    auto memory = guestMemory();
    // A root whose scope a non-C++ unwind skipped: begun, never ended.
    auto ctx = entry(0x82303E90);
    (void)BeginNativeDraw(NativeDrawHook::IndexedUp, ctx, memory.data());
    UNSCOPED_INFO("the skipped root stays active on its thread");
    REQUIRE(nativeDrawThreadActive);
    // The next draw at the same guest stack level cannot be its callee.
    ctx = entry(0x8250C768);
    sub_826A39F8(ctx, memory.data());
    UNSCOPED_INFO("the stale root is reset");
    REQUIRE(!nativeDrawThreadActive);
    remove();
    const auto counters = dispatcher.CurrentFrame();
    UNSCOPED_INFO("a stale root is abandoned and releases its in-flight count");
    REQUIRE((counters.abandoned == 1 && counters.attempted == 1 && counters.nested == 0 &&
             reasonCount(counters.skipped, NativeDrawReason::NoNativeRoute) == 1));
}

void testRemoveFromCallback()
{
    // A failure callback runs inside the hook; removal must refuse rather than wait on itself.
    std::optional<bool>      removed;
    std::chrono::nanoseconds waited{};
    NativeDrawDispatchConfig config;
    config.read   = readFixture;
    config.failed = [&](const NativeDrawFailure&)
    {
        const auto start = std::chrono::steady_clock::now();
        removed          = RemoveNativeDrawDispatcher(5s);
        waited           = std::chrono::steady_clock::now() - start;
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    auto memory = guestMemory();
    auto ctx    = entry(0x8250C768);
    sub_826A39F8(ctx, memory.data());
    UNSCOPED_INFO("removal from a dispatcher callback returns false immediately");
    REQUIRE((removed == false && waited < 1s));
    UNSCOPED_INFO("the root's count is released when the hook returns");
    REQUIRE((!nativeDrawThreadActive && RemoveNativeDrawDispatcher(1s)));
}

void testExitingThreadReleasesStaleRoot()
{
    ScopedDispatcher dispatcher(skipConfig());
    install(dispatcher);
    std::thread exiting([]
                        {
                            auto memory = guestMemory();
                            auto ctx    = entry(0x82303E90);
                            // The scope was skipped and the thread exits without another draw.
                            (void)BeginNativeDraw(NativeDrawHook::IndexedUp, ctx, memory.data());
                        });
    exiting.join();
    remove();
    UNSCOPED_INFO("thread exit abandons its stale root");
    REQUIRE(dispatcher.CurrentFrame().abandoned == 1);
}

// Held lowerer roots commit in guest order, with entry shadow and commit words.
void testHeldLowerer()
{
    std::vector<std::string>          events;
    std::uint64_t                     marks = 0;
    std::vector<NativeDrawSubmission> recorded;
    std::optional<NativeDrawReason>   verdict;
    std::vector<NativeDrawFailure>    failures;
    const auto                        config = [&](NativeDrawMode mode)
    {
        NativeDrawDispatchConfig value;
        value.mode            = mode;
        value.read            = readFixture;
        value.numberOperation = [&]
        {
            return ++marks;
        };
        value.began = [&](const NativeDrawSubmission&)
        {
            events.push_back("began");
        };
        value.committed = [&](const NativeDrawSubmission& submission)
        {
            events.push_back("committed");
            UNSCOPED_INFO("the committed observer sees the commit");
            REQUIRE(submission.commit.has_value());
        };
        value.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason> reason)
        {
            events.push_back("recorded");
            recorded.push_back(submission);
            verdict = reason;
        };
        value.failed = [&](const NativeDrawFailure& failure)
        {
            failures.push_back(failure);
        };
        return value;
    };
    // The caller's out slot for the vertex destination is at [r1+84].
    const auto memoryWithSlots = []
    {
        auto memory = guestMemory();
        store(memory.data(), kStack + 84, 0x7100);
        store(memory.data(), kGraphics + 0x10, 0xABCD0000);
        return memory;
    };
    const auto lower = [](std::vector<std::uint8_t>& memory, std::uint32_t caller = 0x82510BFC)
    {
        auto ctx    = entry(caller);
        ctx.r6.u64  = 4;
        ctx.r9.u64  = 36;
        ctx.r10.u64 = 0x7104;
        sub_826A3048(ctx, memory.data());
        return ctx;
    };
    {
        ScopedDispatcher dispatcher(config(NativeDrawMode::Skip));
        install(dispatcher);
        auto       memory = memoryWithSlots();
        const auto before = ++marks; // a clear before the draw
        lower(memory);
        UNSCOPED_INFO("a direct lowerer root is held, unnumbered, until its commit");
        REQUIRE((events == std::vector<std::string>{ "began" } && dispatcher.CurrentFrame().attempted == 0 && nativeDrawThreadActive));
        // The caller fills the reserved vertices and indices, then commits.
        store(memory.data(), 0x6000, 0x3F800000);
        commit(memory.data());
        const auto after = ++marks; // a clear after the draw
        UNSCOPED_INFO("the commit builds, admits and records the held root once");
        REQUIRE((events == std::vector<std::string>{ "began", "committed", "recorded" } && !nativeDrawThreadActive));
        UNSCOPED_INFO("the held root is numbered at its commit, between the clears around it");
        REQUIRE((recorded.size() == 1 && recorded[0].operationMark > before && recorded[0].operationMark < after && recorded[0].sequence == 1));
        const auto& held = recorded[0];
        UNSCOPED_INFO("the commit reads the published destinations, counts, out slots and shaders");
        REQUIRE((held.commit && held.commit->read && held.commit->pendingEnd == 0x5100 && held.commit->commitEnd == 0x5100 &&
                 held.commit->vertexDest == 0x6000 && held.commit->indexDest == 0x6800 && held.commit->vertexDwords == 36 &&
                 held.commit->indexDwords == 3 && held.commit->vertexOut == 0x6000 && held.commit->indexOut == 0x6800 &&
                 held.commit->vertexShader == 0x2000 && held.commit->pixelShader == 0x2400 && held.commit->declaration == 0x2800));
        UNSCOPED_INFO("the root keeps the shadow from before the lowerer's flush and staging");
        REQUIRE((held.entryState && held.entryState->size() == 0x3500 && load(held.entryState->data(), 0x10) == 0xABCD0000 &&
                 load(held.entryState->data(), 0x18) == 0 && load(held.entryState->data(), 0x3484) == 0));
        UNSCOPED_INFO("the commit's Original still publishes the PM4 end");
        REQUIRE(load(memory.data(), kGraphics + 0x30) == 0x5100);
        remove();
    }
    {
        // A failed reservation stages nothing: no record, and the thread is released.
        events.clear();
        recorded.clear();
        ScopedDispatcher dispatcher(config(NativeDrawMode::Strict));
        install(dispatcher);
        auto memory    = memoryWithSlots();
        lowererFails   = true;
        const auto ctx = lower(memory);
        lowererFails   = false;
        UNSCOPED_INFO("a lowerer failure produces no record");
        REQUIRE((ctx.r3.u32 == kLowerFail && !nativeDrawThreadActive && events == std::vector<std::string>{ "began" }));
        commit(memory.data());
        remove();
        const auto counters = dispatcher.CurrentFrame();
        UNSCOPED_INFO("a failed lowering is counted as an invocation only");
        REQUIRE((counters.attempted == 0 && counters.abandoned == 0 && counters.invocations[3] == 1 && failures.empty() && recorded.empty()));
    }
    for (const auto mode : { NativeDrawMode::Skip, NativeDrawMode::Strict })
    {
        // The caller moves on without a commit: the next draw from its frame
        // refuses the held root, which is never built.
        events.clear();
        recorded.clear();
        failures.clear();
        ScopedDispatcher dispatcher(config(mode));
        install(dispatcher);
        auto memory = memoryWithSlots();
        lower(memory);
        lower(memory);
        UNSCOPED_INFO("a held root without its commit is refused when its caller draws again");
        REQUIRE((recorded.size() == 1 && verdict == NativeDrawReason::UncommittedSinkDraw && !recorded[0].commit &&
                 events == std::vector<std::string>{ "began", "recorded", "began" }));
        commit(memory.data());
        remove();
        const auto  counters = dispatcher.CurrentFrame();
        const auto& refused  = mode == NativeDrawMode::Skip ? counters.skipped : counters.rejected;
        UNSCOPED_INFO("the second root still commits");
        REQUIRE((counters.attempted == 2 && reasonCount(refused, NativeDrawReason::UncommittedSinkDraw) == 1 && recorded.size() == 2 &&
                 recorded[1].commit));
        UNSCOPED_INFO("strict mode fails on an uncommitted sink draw");
        REQUIRE((mode == NativeDrawMode::Skip ? failures.empty()
                                              : failures.size() == 1 && failures[0].reason == NativeDrawReason::UncommittedSinkDraw));
    }
    for (const auto [graphics, stack] : { std::pair{ kGraphics + 0x40, kStack }, std::pair{ kGraphics, kStack - 0x40 } })
    {
        // A commit from another device or frame is not this root's.
        recorded.clear();
        ScopedDispatcher dispatcher(config(NativeDrawMode::Skip));
        install(dispatcher);
        auto memory = memoryWithSlots();
        lower(memory);
        commit(memory.data(), graphics, stack);
        UNSCOPED_INFO("a commit with another device or stack refuses the held root");
        REQUIRE((recorded.size() == 1 && verdict == NativeDrawReason::UncommittedSinkDraw && !recorded[0].commit && !nativeDrawThreadActive));
        remove();
    }
    for (const auto mode : { NativeDrawMode::Skip, NativeDrawMode::Strict })
    {
        // Other PM4 staged after the lowering moves G+0x3484: the commit no
        // longer publishes the held draw, which is refused, not built.
        events.clear();
        recorded.clear();
        failures.clear();
        ScopedDispatcher dispatcher(config(mode));
        install(dispatcher);
        auto memory = memoryWithSlots();
        lower(memory);
        store(memory.data(), kGraphics + 0x3484, load(memory.data(), kGraphics + 0x3484) + 0x40);
        commit(memory.data());
        remove();
        const auto  counters = dispatcher.CurrentFrame();
        const auto& refused  = mode == NativeDrawMode::Skip ? counters.skipped : counters.rejected;
        UNSCOPED_INFO("a commit after G+0x3484 moved refuses the held root as uncommitted");
        REQUIRE((recorded.size() == 1 && verdict == NativeDrawReason::UncommittedSinkDraw && recorded[0].commit &&
                 recorded[0].commit->commitEnd == recorded[0].commit->pendingEnd + 0x40 && events == std::vector<std::string>{ "began", "recorded" } &&
                 reasonCount(refused, NativeDrawReason::UncommittedSinkDraw) == 1 && !nativeDrawThreadActive));
        UNSCOPED_INFO("strict mode fails on a moved pending end");
        REQUIRE((mode == NativeDrawMode::Skip ? failures.empty()
                                              : failures.size() == 1 && failures[0].reason == NativeDrawReason::UncommittedSinkDraw));
    }
    {
        // Commits without a held root: none at all, and one after a direct
        // NonindexedSink call, which stays out of scope.
        recorded.clear();
        ScopedDispatcher dispatcher(config(NativeDrawMode::Skip));
        install(dispatcher);
        auto memory = memoryWithSlots();
        commit(memory.data());
        auto ctx = entry(0x8250E94C);
        sub_826A2B58(ctx, memory.data());
        commit(memory.data());
        // The IndexedUp wrapper commits its child inline; its root is never held.
        ctx = entry(0x82303E90);
        sub_826A3568(ctx, memory.data());
        UNSCOPED_INFO("commits without a held root change nothing, and the IndexedUp child is not held");
        REQUIRE((!nativeDrawThreadActive && recorded.size() == 2 && !recorded[0].commit && !recorded[1].commit &&
                 !recorded[1].entryState && recorded[1].hook == NativeDrawHook::IndexedUp));
        commit(memory.data());
        remove();
        UNSCOPED_INFO("only the sink and the IndexedUp draw are numbered");
        REQUIRE(dispatcher.CurrentFrame().attempted == 2);
    }
    enum class Ledgered
    {
        FailedThenCommitted,
        OpenAtEntry,
        ThreadExitNextDraw,
        ThreadExitRemoval,
    };
    for (const auto scenario : { Ledgered::FailedThenCommitted, Ledgered::OpenAtEntry, Ledgered::ThreadExitNextDraw, Ledgered::ThreadExitRemoval })
    {
        // The ledger wired as src/app.cpp wires it: a held root opens its draw
        // at the commit, so a failed lowering leaves nothing open for the next
        // draw to abandon. OpenAtEntry is the entry wiring that would.
        const bool openAtEntry = scenario == Ledgered::OpenAtEntry;

        struct Sink final : rerevved::gpu::completion::IGuestProgressSink
        {
            bool WritePhysical(std::uint32_t, std::uint32_t) override
            {
                return true;
            }

            std::optional<std::uint32_t> ReadPhysical(std::uint32_t) override
            {
                return 0;
            }

            rerevved::gpu::completion::InterruptResult RaiseCallbackInterrupt(std::uint32_t) override
            {
                return rerevved::gpu::completion::InterruptResult::Raised;
            }
        } sink;

        std::vector<std::string>                    ledgerFailures;
        rerevved::gpu::completion::CompletionLedger ledger({ NativeDrawMode::Strict, &sink, nullptr, [&](const rerevved::gpu::completion::LedgerFailure& failure)
                                                             {
                                                                 ledgerFailures.push_back(failure.detail);
                                                             } });
        ledger.BeginRingEpoch();
        ledger.RegisterWriteback(0x1000);
        recorded.clear();
        failures.clear();
        auto wired  = config(NativeDrawMode::Strict);
        wired.admit = [](const NativeDrawSubmission&) -> std::optional<NativeDrawReason>
        {
            return std::nullopt;
        };
        wired.began = [&](const NativeDrawSubmission& submission)
        {
            if (openAtEntry || !NativeDrawDefersToCommit(submission.hook, submission.caller))
                ledger.BeginDraw(submission.hook, submission.caller);
        };
        wired.committed = [&](const NativeDrawSubmission& submission)
        {
            if (!openAtEntry)
                ledger.BeginDraw(submission.hook, submission.caller);
        };
        wired.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason> reason)
        {
            recorded.push_back(submission);
            ledger.FinishDraw(submission.operationMark, submission.hook, submission.caller, reason);
        };
        ScopedDispatcher dispatcher(wired);
        install(dispatcher);
        if (scenario == Ledgered::ThreadExitNextDraw || scenario == Ledgered::ThreadExitRemoval)
        {
            // The thread ends while its lowering is held, never committed. Its
            // teardown only queues the root; a live entry refuses it.
            std::thread caller([&]
                               {
                                   auto memory = memoryWithSlots();
                                   lower(memory);
                               });
            caller.join();
            UNSCOPED_INFO("thread exit records nothing on the exiting thread");
            REQUIRE((recorded.empty() && failures.empty() && !ledger.Failure()));
            const bool nextDraw = scenario == Ledgered::ThreadExitNextDraw;
            if (nextDraw)
            {
                auto memory = memoryWithSlots();
                lower(memory);
                commit(memory.data());
            }
            remove();
            const auto failure = ledger.Failure();
            UNSCOPED_INFO((nextDraw ? "the next draw from another thread first refuses the exited thread's held root in the record and the strict ledger"
                                    : "removal refuses the exited thread's held root in the record and the strict ledger"));
            REQUIRE((recorded.size() == (nextDraw ? 2U : 1U) && !recorded[0].commit && (!nextDraw || recorded[1].commit) && failures.size() == 1 &&
                     failures[0].reason == NativeDrawReason::UncommittedSinkDraw && failure && failure->find("uncommitted_sink_draw") != std::string::npos));
            continue;
        }
        auto memory  = memoryWithSlots();
        lowererFails = true;
        lower(memory);
        lowererFails = false;
        lower(memory);
        commit(memory.data());
        remove();
        const auto failure = ledger.Failure();
        if (openAtEntry)
        {
            UNSCOPED_INFO("opening the ledger draw at entry abandons a failed lowering");
            REQUIRE((failure && failure->find("draw_abandoned") != std::string::npos));
        }
        else
        {
            UNSCOPED_INFO("a failed lowering then a committed one leave the strict ledger healthy");
            REQUIRE((!failure && ledgerFailures.empty() && failures.empty() && recorded.size() == 1 && recorded[0].commit));
        }
    }
    {
        // Two threads exit holding their roots. Removal drains both as one
        // batch; a removal from a refusal callback returns false at once and
        // the batch still refuses the second orphan against live state.
        recorded.clear();
        auto              reentrant = config(NativeDrawMode::Skip);
        std::vector<bool> inner;
        reentrant.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason> reason)
        {
            recorded.push_back(submission);
            verdict = reason;
            inner.push_back(RemoveNativeDrawDispatcher(20ms));
        };
        ScopedDispatcher dispatcher(reentrant);
        install(dispatcher);
        // Both roots are held before either thread exits, so neither entry drains.
        std::latch               lowered(2);
        std::vector<std::thread> callers;
        for (int i = 0; i < 2; ++i)
            callers.emplace_back([&]
                                 {
                                     auto memory = memoryWithSlots();
                                     lower(memory);
                                     lowered.arrive_and_wait();
                                 });
        for (auto& caller : callers)
            caller.join();
        UNSCOPED_INFO("both exits only queue their roots");
        REQUIRE(recorded.empty());
        UNSCOPED_INFO("removal completes after draining");
        REQUIRE(RemoveNativeDrawDispatcher(1s));
        UNSCOPED_INFO("a removal from a drain callback returns false and the batch refuses both orphans");
        REQUIRE((recorded.size() == 2 && inner == std::vector<bool>{ false, false } && verdict == NativeDrawReason::UncommittedSinkDraw &&
                 reasonCount(dispatcher.CurrentFrame().skipped, NativeDrawReason::UncommittedSinkDraw) == 2));
    }
    {
        // The exit allocates nothing: the held root's node was reserved when
        // the lowerer returned.
        recorded.clear();
        ScopedDispatcher dispatcher(config(NativeDrawMode::Skip));
        install(dispatcher);
        std::thread::id callerId;
        std::latch      lowered(1), go(1);
        std::thread     caller([&]
                               {
                               auto memory = memoryWithSlots();
                               lower(memory);
                               callerId = std::this_thread::get_id();
                               lowered.count_down();
                               go.wait();
                               });
        lowered.wait();
        {
            // The exit runs with this thread's allocations failing; nothing
            // asserts until the scope ends.
            rerevved::tests::allocation::ScopedThreadFailure failing(callerId);
            go.count_down();
            caller.join();
        }
        remove();
        UNSCOPED_INFO("a thread exit that cannot allocate still queues its held root for refusal");
        REQUIRE((recorded.size() == 1 && verdict == NativeDrawReason::UncommittedSinkDraw));
    }
    {
        // A removal paused inside its lock, before withdrawal, keeps every
        // other removal from returning true or touching the installed pointer.
        recorded.clear();
        auto dispatcher = std::make_unique<ScopedDispatcher>(config(NativeDrawMode::Skip));
        install(*dispatcher);
        std::thread caller([&]
                           {
                               auto memory = memoryWithSlots();
                               lower(memory);
                           });
        caller.join();
        static std::latch* paused = nullptr;
        static std::latch* resume = nullptr;
        std::latch         pausedAt(1), resumeAt(1);
        paused                         = &pausedAt;
        resume                         = &resumeAt;
        detail::nativeDrawRemovalPause = []
        {
            detail::nativeDrawRemovalPause = nullptr;
            paused->count_down();
            resume->wait();
        };
        bool        first = false;
        std::thread firstRemover([&]
                                 {
                                     first = RemoveNativeDrawDispatcher(2s);
                                 });
        pausedAt.wait();
        const bool       timedOut = RemoveNativeDrawDispatcher(20ms);
        ScopedDispatcher probe(config(NativeDrawMode::Skip));
        const bool       stillInstalled = !InstallNativeDrawDispatcher(probe);
        UNSCOPED_INFO("a removal that times out on the lock leaves the dispatcher installed");
        REQUIRE((!timedOut && stillInstalled));
        std::atomic<bool> secondDone{ false };
        bool              second = false;
        std::thread       secondRemover([&]
                                        {
                                      second = RemoveNativeDrawDispatcher(2s);
                                      secondDone.store(true);
                                        });
        std::this_thread::sleep_for(100ms);
        const bool earlyReturn = secondDone.load();
        resumeAt.count_down();
        firstRemover.join();
        secondRemover.join();
        UNSCOPED_INFO("a second removal waits for a paused one, which drains its orphan once");
        REQUIRE((!earlyReturn && first && second && recorded.size() == 1));
        dispatcher.reset();
    }
    {
        // Two concurrent removals are serialized: each returns true only once
        // every orphan's refusal callback has finished, and each orphan is
        // refused once.
        recorded.clear();
        std::mutex       recordMutex;
        std::atomic<int> running{ 0 };
        auto             slow = config(NativeDrawMode::Skip);
        slow.recorded         = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
        {
            ++running;
            std::this_thread::sleep_for(30ms);
            {
                std::lock_guard lock(recordMutex);
                recorded.push_back(submission);
            }
            --running;
        };
        ScopedDispatcher dispatcher(slow);
        install(dispatcher);
        std::latch               lowered(2);
        std::vector<std::thread> callers;
        for (int i = 0; i < 2; ++i)
            callers.emplace_back([&]
                                 {
                                     auto memory = memoryWithSlots();
                                     lower(memory);
                                     lowered.arrive_and_wait();
                                 });
        for (auto& caller : callers)
            caller.join();
        std::atomic<int>         settled{ 0 };
        std::vector<std::thread> removers;
        for (int i = 0; i < 2; ++i)
            removers.emplace_back([&]
                                  {
                                      if (!RemoveNativeDrawDispatcher(2s))
                                          return;
                                      std::lock_guard lock(recordMutex);
                                      if (running == 0 && recorded.size() == 2)
                                          ++settled;
                                  });
        for (auto& remover : removers)
            remover.join();
        UNSCOPED_INFO("both concurrent removals return after every orphan is refused, once each");
        REQUIRE((settled == 2 && recorded.size() == 2));
    }
    for (const bool destroy : { false, true })
    {
        // Dispatcher A's removal times out with a root held. No dispatcher
        // installs until a removal that returns true drains A's orphan, or A
        // is destroyed and drops it unrefused; B's orphans keep FIFO order.
        constexpr std::uint32_t                kCallerA = 0x82510C40;
        constexpr std::array<std::uint32_t, 3> kCallersB{ 0x82510C10, 0x82510C20, 0x82510C30 };
        recorded.clear();
        auto first = std::make_unique<ScopedDispatcher>(config(NativeDrawMode::Skip));
        install(*first);
        std::latch  lowered(1), release(1);
        std::thread caller([&]
                           {
                               auto memory = memoryWithSlots();
                               lower(memory, kCallerA);
                               lowered.count_down();
                               release.wait();
                           });
        lowered.wait();
        UNSCOPED_INFO("A's removal times out while its root is held");
        REQUIRE(!RemoveNativeDrawDispatcher(20ms));
        // A is withdrawn and awaits a removal; destroying it is the case under test.
        installedByTest = nullptr;
        ScopedDispatcher second(config(NativeDrawMode::Skip));
        UNSCOPED_INFO("no dispatcher installs while A's root is held");
        REQUIRE(!InstallNativeDrawDispatcher(second));
        release.count_down();
        caller.join();
        UNSCOPED_INFO("no dispatcher installs while A's orphan awaits a removal");
        REQUIRE(!InstallNativeDrawDispatcher(second));
        if (destroy)
            first.reset();
        else
        {
            UNSCOPED_INFO("a later removal refuses A's orphan before returning true");
            REQUIRE((RemoveNativeDrawDispatcher(1s) && recorded.size() == 1 && recorded[0].caller == kCallerA));
        }
        install(second);
        // Every B root is held before any exits, so no draw entry drains a
        // predecessor and the queue alone orders the refusals.
        std::latch                loweredB(3);
        std::array<std::latch, 3> releaseB{ std::latch(1), std::latch(1), std::latch(1) };
        std::vector<std::thread>  callers;
        for (std::size_t i = 0; i < kCallersB.size(); ++i)
            callers.emplace_back([&, i]
                                 {
                                     auto memory = memoryWithSlots();
                                     lower(memory, kCallersB[i]);
                                     loweredB.count_down();
                                     releaseB[i].wait();
                                 });
        loweredB.wait();
        for (std::size_t i = 0; i < callers.size(); ++i)
        {
            releaseB[i].count_down();
            callers[i].join();
        }
        remove();
        const std::size_t base = destroy ? 0 : 1;
        UNSCOPED_INFO((destroy ? "a destroyed A's node is never refused; B's orphans are refused in exit order"
                               : "B's orphans are refused after A's, in exit order"));
        REQUIRE((recorded.size() == base + 3 && recorded[base].caller == kCallersB[0] && recorded[base + 1].caller == kCallersB[1] &&
                 recorded[base + 2].caller == kCallersB[2]));
        first.reset();
    }
    {
        // Removal waits through a held root; its own thread cannot wait on it.
        auto dispatcher = std::make_unique<ScopedDispatcher>(skipConfig());
        install(*dispatcher);
        std::latch          held(1), release(1);
        std::optional<bool> removedFromHolder;
        std::thread         holder([&]
                                   {
                               auto memory = guestMemory();
                               auto ctx    = entry(0x82510BFC);
                               sub_826A3048(ctx, memory.data());
                               removedFromHolder = RemoveNativeDrawDispatcher(5s);
                               held.count_down();
                               release.wait();
                               commit(memory.data());
                                   });
        held.wait();
        UNSCOPED_INFO("the holding thread's removal returns false at once");
        REQUIRE(removedFromHolder == false);
        UNSCOPED_INFO("removal times out while a root is held");
        REQUIRE(!RemoveNativeDrawDispatcher(20ms));
        release.count_down();
        holder.join();
        UNSCOPED_INFO("removal completes once the held root commits");
        REQUIRE(RemoveNativeDrawDispatcher(1s));
        UNSCOPED_INFO("a root held across removal is still numbered at its commit");
        REQUIRE(dispatcher->CurrentFrame().attempted == 1);
        dispatcher.reset();
    }
}

struct SceneDraw
{
    std::uint64_t sequence = 0, frame = 0;
    std::uint32_t entry = 0, caller = 0, graphics = 0;
};

// Reads top-level draw fields from a scene capture events.toml without loading
// the whole table. Rejects any shape it does not understand.
bool loadSceneDraws(std::istream& file, std::vector<SceneDraw>& draws, std::string& error)
{
    draws.clear();

    struct Event
    {
        std::optional<std::string>   kind;
        std::optional<std::uint64_t> sequence, frame, entry, caller, graphics;
    } event;

    bool        started = false, topLevel = false;
    int         arrayDepth = 0;
    std::size_t lineNumber = 0;
    const auto  fail       = [&](const std::string& reason)
    {
        error = "line " + std::to_string(lineNumber) + ": " + reason;
        return false;
    };
    const auto flush = [&]
    {
        if (!started)
            return true;
        if (!event.kind)
            return fail("events block without kind");
        if (*event.kind == "draw")
        {
            if (!event.sequence || !event.frame || !event.entry || !event.caller || !event.graphics)
                return fail("draw event without sequence, frame, entry, caller_lr or raw r3");
            draws.push_back({ *event.sequence, *event.frame, static_cast<std::uint32_t>(*event.entry), static_cast<std::uint32_t>(*event.caller), static_cast<std::uint32_t>(*event.graphics) });
        }
        event = {};
        return true;
    };
    // Unsigned values are bare digits or single-quoted digits.
    const auto number = [&](std::string value, std::optional<std::uint64_t>& out)
    {
        if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'')
            value = value.substr(1, value.size() - 2);
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
            return fail("unrecognized number '" + value + "'");
        out = std::stoull(value);
        return true;
    };
    std::string line;
    while (std::getline(file, line))
    {
        ++lineNumber;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const auto start = line.find_first_not_of(' ');
        if (start == std::string::npos)
            continue;
        if (!arrayDepth && line[start] == '[')
        {
            if (line == "[[events]]")
            {
                if (!flush())
                    return false;
                started  = true;
                topLevel = true;
            }
            else
                topLevel = false;
            continue;
        }
        const auto equals = arrayDepth ? std::string::npos : line.find(" = ");
        char       quote  = 0;
        for (std::size_t i = 0; i < line.size(); ++i)
        {
            const char c = line[i];
            if (quote == '"' && c == '\\')
                ++i;
            else if (quote)
                quote = c == quote ? 0 : quote;
            else if (c == '\'' || c == '"')
                quote = c;
            else if (c == '[')
                ++arrayDepth;
            else if (c == ']')
                --arrayDepth;
        }
        if (quote || arrayDepth < 0)
            return fail("unbalanced quoting or brackets");
        if (!topLevel || equals == std::string::npos || !started)
            continue;
        const auto key = line.substr(0, equals), value = line.substr(equals + 3);
        bool       ok = true;
        if (key == "kind")
        {
            if (value.size() < 2 || value.front() != '\'' || value.back() != '\'')
                return fail("kind is not a single-quoted string");
            event.kind = value.substr(1, value.size() - 2);
        }
        else if (key == "sequence")
            ok = number(value, event.sequence);
        else if (key == "frame")
            ok = number(value, event.frame);
        else if (key == "entry")
            ok = number(value, event.entry);
        else if (key == "caller_lr")
            ok = number(value, event.caller);
        else if (key == "raw_r3_r10_u64" && value != "[")
        {
            // Draw events print it on one line; a multi-line array leaves r3 unset.
            const auto first = value.find('\''), last = value.find('\'', first + 1);
            if (value.front() != '[' || first == std::string::npos || last == std::string::npos)
                return fail("raw_r3_r10_u64 is not a one-line quoted array");
            ok = number(value.substr(first, last - first + 1), event.graphics);
        }
        if (!ok)
            return false;
    }
    if (arrayDepth)
        return fail("unterminated array");
    return flush();
}

bool loadSceneDraws(const std::filesystem::path& path, std::vector<SceneDraw>& draws, std::string& error)
{
    std::ifstream file(path);
    if (!file)
    {
        error = "scene events file must open";
        return false;
    }
    return loadSceneDraws(file, draws, error);
}

struct ReplayResult
{
    std::uint64_t                        snapshots = 0, paired = 0;
    NativeDrawFrameCounters              totals;
    std::vector<NativeDrawFrameCounters> frames;
    std::vector<std::uint64_t>           captureFrames;
};

// Child replay requires immediate same graphics-pointer sequence; LR mismatch
// counts independently.
ReplayResult replaySceneDraws(const std::vector<SceneDraw>& draws)
{
    ScopedDispatcher dispatcher(skipConfig());
    install(dispatcher);
    auto         memory = guestMemory();
    ReplayResult result;
    result.snapshots = draws.size();
    for (std::size_t i = 0; i < draws.size(); ++i)
    {
        if (!i || draws[i].frame != draws[i - 1].frame)
        {
            if (i)
                result.frames.push_back(dispatcher.CloseFrame());
            result.captureFrames.push_back(draws[i].frame);
        }
        const auto hook = FindNativeDrawHook(draws[i].entry);
        UNSCOPED_INFO("scene draw entry must be one of the six draw hooks");
        REQUIRE(hook.has_value());
        outerChildren     = 0;
        replayChildCaller = 0;
        if (i + 1 < draws.size())
        {
            const auto& next  = draws[i + 1];
            const auto  child = FindNativeDrawHook(next.entry);
            if (next.sequence == draws[i].sequence + 1 && next.frame == draws[i].frame && next.graphics == draws[i].graphics &&
                ((*hook == NativeDrawHook::IndexedUp && child == NativeDrawHook::IndexedUpLowerer) ||
                 (*hook == NativeDrawHook::NonindexedUp && child == NativeDrawHook::NonindexedSink)))
            {
                outerChildren     = 1;
                replayChildCaller = next.caller;
            }
        }
        auto ctx = entry(draws[i].caller);
        wrapper (*hook)(ctx, memory.data());
        // A capture records no commit; a direct lowerer's caller always makes one.
        if (NativeDrawDefersToCommit(*hook, draws[i].caller))
            commit(memory.data());
        result.paired += outerChildren;
        i += outerChildren;
    }
    outerChildren     = 1;
    replayChildCaller = 0;
    remove();
    if (!draws.empty())
        result.frames.push_back(dispatcher.CloseFrame());
    result.totals = dispatcher.Totals();
    return result;
}

// Developer builds record shader harvests; the shipping build has none, so the
// guard-order assertions around a harvest still run and only the harvest arming
// and its Diagnostics outcome are conditional.
inline constexpr bool kDeveloperBuild = REREVVED_DEVELOPER != 0;

#if REREVVED_DEVELOPER
void harvestObserver(const rerevved::gpu::diagnostics::ShaderHarvestCall&) noexcept
{
}
#endif

void armShaderHarvest([[maybe_unused]] bool armed) noexcept
{
#if REREVVED_DEVELOPER
    rerevved::gpu::diagnostics::shaderHarvestObserver.store(armed ? harvestObserver : nullptr);
#endif
}

// The route trace and scene sessions are one per process, and the IndexedBuffer
// test holds them open, so it calls this in each window: with the wrapper cvar
// on, both wrappers run Original and count as a diagnostics fallback.
void requireUserPointerKeepsOriginal(const char* message)
{
    struct Wrapper
    {
        UserPointerWrapper id;
        NativeDrawHook     hook;
        std::uint32_t      caller;
    };

    ScopedDispatcher dispatcher(skipConfig());
    REXCVAR_SET(native_consume_user_pointer, true);
    DEV_DO(TakeUserPointerConsumeCounts());
    for (const auto& w : { Wrapper{ UserPointerWrapper::IndexedUp, NativeDrawHook::IndexedUp, 0x82303E90 },
                           Wrapper{ UserPointerWrapper::NonindexedUp, NativeDrawHook::NonindexedUp, 0x82304258 } })
    {
        const auto slot      = static_cast<std::size_t>(w.id);
        const auto originals = wrapperOriginals[slot].load();
        auto       memory    = guestMemory();
        auto       ctx       = entry(w.caller);
        // The stride byte matches G+0x2E38, so only the diagnostics apply.
        store(memory.data(), kGraphics + kIndexedBufferStrideByteOffset, ((w.id == UserPointerWrapper::IndexedUp ? 0U : ctx.r7.u32) >> 2 & 0xFF) << 24);
        install(dispatcher);
        wrapper(w.hook)(ctx, memory.data());
        remove();
#if REREVVED_DEVELOPER
        const auto counts                                                     = TakeUserPointerConsumeCounts();
        auto       one                                                        = decltype(counts.fallback){};
        one[slot][static_cast<std::size_t>(UserPointerFallback::Diagnostics)] = 1;
#endif
        UNSCOPED_INFO(message);
        REQUIRE((wrapperOriginals[slot] == originals + 1 && DEV_CHECK(counts.consumed == decltype(counts.consumed){}) && DEV_CHECK(counts.fallback == one)));
    }
    REXCVAR_SET(native_consume_user_pointer, false);
}

// Dirty bit 0x80000 triggers 0x826ADD88 VS fetch patch on cache miss; consume
// requires hit or no patch.
std::uint32_t failBegin = 0, failEnd = 0;

bool failingReader(const std::uint8_t* base, std::uint32_t address, std::uint32_t& value)
{
    return !(address >= failBegin && address < failEnd) && readFixture(base, address, value);
}

struct FetchHarness
{
    using Memory = std::vector<std::uint8_t>;
    using Adjust = std::function<void(Memory&)>;

    bool                                                                                                                userPointer = false;
    std::function<void(std::uint32_t, const Adjust&, std::optional<std::uint32_t>, const char*)>                        consumed;
    std::function<void(std::uint32_t, const Adjust&, std::optional<std::uint32_t>, IndexedBufferFallback, const char*)> fallback;
};

void testVertexFetchPatch(const FetchHarness& h)
{
    using Memory = FetchHarness::Memory;
    // The fixture names VS 0x2000 (header flags at +872, cache record v at +40+416v)
    // and the declaration 0x2800 (masks at +32 and +40, tag at +48). Zeroed memory
    // is a hit: equal tags and empty masks.
    constexpr std::uint32_t kVs = 0x2000, kVd = 0x2800, kDirty = 0x00080000;
    constexpr std::uint32_t kRecord0 = kVs + 40, kRecord1 = kVs + 40 + 416, kFlags = kVs + 872, kMask = kVd + 32, kTag = kVd + 48;
    constexpr std::uint32_t kStream = kGraphics + 0x30F0, kNoPixel = kGraphics + 0x3194, kMode = kGraphics + 0x2954;
    constexpr std::uint32_t kTagValue = 0x1234;
    const auto              set       = [](Memory& memory, std::uint32_t address, std::uint32_t value)
    {
        store(memory.data(), address, value);
    };
    const auto both = [](FetchHarness::Adjust a, FetchHarness::Adjust b) -> FetchHarness::Adjust
    {
        return [=](Memory& memory)
        {
            a(memory);
            b(memory);
        };
    };
    const FetchHarness::Adjust none = [](Memory&)
    {
    };
    // The declaration's tag differs from the record's.
    const FetchHarness::Adjust tagMiss = [&](Memory& memory)
    {
        set(memory, kTag, kTagValue);
    };
    // Equal tags, so only the stride bytes decide.
    const FetchHarness::Adjust tagged = [&](Memory& memory)
    {
        set(memory, kTag, kTagValue);
        set(memory, kRecord0, kTagValue);
        set(memory, kRecord1, kTagValue);
    };
    const auto word = [&](std::uint32_t address, std::uint32_t value) -> FetchHarness::Adjust
    {
        return [=](Memory& memory)
        {
            store(memory.data(), address, value);
        };
    };
    const auto consumed = [&](const FetchHarness::Adjust& adjust, const std::string& message)
    {
        h.consumed(kDirty, adjust, std::nullopt, message.c_str());
    };
    const auto fell = [&](const FetchHarness::Adjust& adjust, const std::string& message)
    {
        h.fallback(kDirty, adjust, std::nullopt, IndexedBufferFallback::DirtyVertexFetch, message.c_str());
    };

    consumed(none, "a dirty 0x80000 root whose fetch cache hits is consumed");
    consumed(tagged, "equal fetch cache tags with empty masks hit");
    fell(tagMiss, "a fetch cache tag that differs from the declaration's runs Original");
    fell(
        [&](Memory& memory)
        {
            set(memory, kRecord0, kTagValue);
        },
        "a record tag that differs from the declaration's runs Original");

    // The stride bytes under the masks: each of the four words of the two streams.
    struct Stride
    {
        const char*   name;
        std::uint32_t record, stream, mask;
    };

    for (const auto& s : { Stride{ "stream 0 high", kRecord0 + 8, kStream, kMask },
                           Stride{ "stream 0 low", kRecord0 + 12, kStream + 4, kMask + 4 },
                           Stride{ "stream 1 high", kRecord0 + 16, kStream + 8, kMask + 8 },
                           Stride{ "stream 1 low", kRecord0 + 20, kStream + 12, kMask + 12 } })
    {
        // The top byte of stream 0 is a wrapper's stride and is tested apart.
        const std::uint32_t top    = s.stream == kStream ? 0x00FFFFFF : 0xFFFFFFFF;
        const std::uint32_t value  = 0x00123456;
        const auto          shaped = [&](std::uint32_t streamValue, std::uint32_t mask)
        {
            return both(tagged,
                        [=](Memory& memory)
                        {
                            set(memory, s.record, value);
                            set(memory, s.stream, streamValue);
                            set(memory, s.mask, mask);
                        });
        };
        const std::string name  = s.name;
        const auto        cache = [&](const char* what)
        {
            return name + ' ' + what;
        };
        consumed(shaped(value, top), cache("stride equal under its mask is consumed"));
        fell(shaped(value ^ 0x1, top), cache("stride that differs under its mask runs Original"));
        consumed(shaped(value ^ 0x1, top & ~0x1U), cache("stride that differs only outside its mask is consumed"));
        consumed(shaped(value ^ 0x1, 0), cache("stride that differs under an empty mask is consumed"));
    }
    // A mask applies to its own stream only.
    consumed(both(tagged,
                  [&](Memory& memory)
                  {
                      set(memory, kMask, 0x00FFFFFF);
                      set(memory, kMask + 4, 0xFFFFFFFF);
                      set(memory, kStream + 8, 0x1);
                      set(memory, kStream + 12, 0x1);
                  }),
             "a stream 1 stride difference under only a stream 0 mask is consumed");
    consumed(both(tagged,
                  [&](Memory& memory)
                  {
                      set(memory, kMask + 8, 0xFFFFFFFF);
                      set(memory, kMask + 12, 0xFFFFFFFF);
                      set(memory, kStream + 4, 0x1);
                      set(memory, kStream, 0x00000001);
                  }),
             "a stream 0 stride difference under only a stream 1 mask is consumed");

    if (!h.userPointer)
    {
        // The IndexedBuffer entry compares G+0x30F0 as it is, top byte included.
        const auto topByte = [&](std::uint32_t streamValue, std::uint32_t mask)
        {
            return both(tagged,
                        [=](Memory& memory)
                        {
                            set(memory, kRecord0 + 8, 0xAB000000);
                            set(memory, kStream, streamValue);
                            set(memory, kMask, mask);
                        });
        };
        consumed(topByte(0xAB000000, 0xFF000000), "an equal stream 0 top byte is consumed");
        fell(topByte(0xAC000000, 0xFF000000), "a stream 0 top byte that differs under its mask runs Original");
        consumed(topByte(0xAC000000, 0x00FFFFFF), "a stream 0 top byte that differs outside its mask is consumed");
    }
    else
    {
        // A wrapper's nested call stores (stride >> 2) & 0xFF in the top byte first;
        // the stride 0x1234 gives 0x8D. The cache holds the stride and G+0x30F0 another: a hit.
        const auto strided = [&](std::uint32_t recordValue, std::uint32_t streamValue, std::uint32_t mask)
        {
            return both(tagged,
                        [=](Memory& memory)
                        {
                            set(memory, kRecord0 + 8, recordValue);
                            set(memory, kStream, streamValue);
                            set(memory, kMask, mask);
                        });
        };
        constexpr std::uint32_t kStride = 0x1234;
        h.consumed(kDirty, strided(0x8D123456, 0x00123456, 0xFFFFFFFF), kStride, "the wrapper stride byte replaces G+0x30F0 in the cache comparison");
        h.fallback(kDirty, strided(0x00123456, 0x8D123456, 0xFFFFFFFF), kStride, IndexedBufferFallback::DirtyVertexFetch, "the wrapper stride byte is compared, not the byte G+0x30F0 holds");
        h.fallback(kDirty, strided(0x8D123456, 0x8D123457, 0xFFFFFFFF), kStride, IndexedBufferFallback::DirtyVertexFetch, "only the top byte of stream 0 is replaced, the other bytes of G+0x30F0 are compared");
        h.consumed(kDirty, strided(0x8D123456, 0x00123456, 0x00FFFFFF), kStride, "a wrapper stride byte outside the mask is not compared");
        h.consumed(kDirty, strided(0x8D123456, 0x0F123456, 0xFFFFFFFF), kStride, "the wrapper stride byte replaces the top byte of G+0x30F0 rather than merging with it");
        h.fallback(kDirty, strided(0x8D123456, 0x8D123456, 0xFF000000), 0x1238, IndexedBufferFallback::DirtyVertexFetch, "a different wrapper stride byte differs from the cache");
        // The stride that dirties the root also consults the cache: G+0x2E38 holds another byte.
        const FetchHarness::Adjust differing = [&](Memory& memory)
        {
            set(memory, kGraphics + 0x2E38, 0x01000000);
        };
        h.fallback(0x00020000, both(tagMiss, differing), kStride, IndexedBufferFallback::DirtyVertexFetch, "a stride-dirtied root with a fetch cache miss runs Original");
        h.consumed(0x00020000, both(tagged, differing), kStride, "a stride-dirtied root with a fetch cache hit is consumed");
    }

    // The variant selection: without a PS and with VS flag 0x20 the second record is used.
    const auto records = [&](std::uint32_t tag0, std::uint32_t tag1, std::uint32_t flags, bool pixel)
    {
        return FetchHarness::Adjust{ [=](Memory& memory)
                                     {
                                         set(memory, kTag, kTagValue);
                                         set(memory, kRecord0, tag0);
                                         set(memory, kRecord1, tag1);
                                         set(memory, kFlags, flags);
                                         if (!pixel)
                                         {
                                             set(memory, kNoPixel, 0);
                                             set(memory, kMode, 5);
                                         }
                                     } };
    };
    consumed(records(kTagValue, 0, 0, true), "with a PS record 0 is tested: a hit");
    fell(records(0, kTagValue, 0, true), "with a PS record 0 is tested: a miss");
    consumed(records(kTagValue, 0, 0x20, true), "with a PS and VS flag 0x20 record 0 is still tested: a hit");
    fell(records(0, kTagValue, 0x20, true), "with a PS and VS flag 0x20 record 0 is still tested: a miss");
    consumed(records(kTagValue, 0, 0, false), "without a PS and without VS flag 0x20 record 0 is tested: a hit");
    fell(records(0, kTagValue, 0, false), "without a PS and without VS flag 0x20 record 0 is tested: a miss");
    consumed(records(kTagValue, 0, 0x10, false), "without a PS and with other VS flags than 0x20 record 0 is tested: a hit");
    fell(records(0, kTagValue, 0x10, false), "without a PS and with other VS flags than 0x20 record 0 is tested: a miss");
    consumed(records(0, kTagValue, 0x20, false), "without a PS and with VS flag 0x20 record 1 is tested: a hit");
    fell(records(kTagValue, 0, 0x20, false), "without a PS and with VS flag 0x20 record 1 is tested: a miss");
    {
        // Record 1's stride bytes are at +456+8.
        const auto second = [&](std::uint32_t recordValue)
        {
            return both(records(kTagValue, kTagValue, 0x20, false),
                        [=](Memory& memory)
                        {
                            set(memory, kRecord1 + 12, recordValue);
                            set(memory, kMask + 4, 0xFF);
                            set(memory, kStream + 4, 0x2);
                        });
        };
        consumed(second(0x2), "record 1's stride bytes are compared: a hit");
        fell(second(0x1), "record 1's stride bytes are compared: a miss");
    }

    // The conditions without a patch admit even on a miss.
    // With no declaration the read at address 48 would miss against record 0 if it were made.
    consumed(both(word(48, kTagValue), word(kGraphics + 0x2E2C, 0)), "a root without a declaration is consumed on a cache miss");
    consumed(both(tagMiss, word(kFlags, 0x40)), "a VS with header flag 0x40 is consumed on a cache miss");
    consumed(both(tagMiss, word(kGraphics + 0x2ABC, 0x00008000)), "a root with G+0x2ABE bit 0x80 is consumed on a cache miss");
    consumed(word(kFlags, 0xFFFFFFBF), "other VS header flags do not stop the cache test: a hit is consumed");
    fell(both(tagMiss, word(kFlags, 0xFFFFFFBF)), "other VS header flags do not stop the cache test: a miss runs Original");
    fell(both(tagMiss, word(kGraphics + 0x2ABC, 0x00DF3F00)), "other G+0x2ABD and G+0x2ABE bits do not stop the cache test");

    // Unreadable words.
    constexpr std::uint32_t kUnreadable = 0x7FF0;
    const auto              unreadable  = [&](const FetchHarness::Adjust& adjust, const char* message)
    {
        h.fallback(kDirty, adjust, std::nullopt, IndexedBufferFallback::Unreadable, message);
    };
    unreadable(word(kGraphics + 0x2E2C, kUnreadable), "an unreadable declaration runs Original");
    unreadable(word(kGraphics + 0x2E2C, 0x7FD0), "an unreadable declaration tag runs Original");
    unreadable(word(kGraphics + 0x2E2C, 0x7FDC), "a declaration whose tag lies past the readable range runs Original");
    unreadable(word(kGraphics + 0x3198, kUnreadable), "an unreadable VS header flag word runs Original");
    unreadable(word(kGraphics + 0x3198, 0x7E20), "an unreadable VS header flag word runs Original though its cache records are readable");
    // Word reads do not wrap.
    unreadable(word(kGraphics + 0x2E2C, 0xFFFFFFFE), "a declaration at the end of the address space runs Original");
    unreadable(word(kGraphics + 0x3198, 0xFFFFFFFE), "a VS at the end of the address space runs Original");

    // The existing guards are reported first.
    h.fallback(kDirty, both(tagMiss, word(kGraphics + 0x2ABC, 0x00004000)), std::nullopt, IndexedBufferFallback::DirtyRecorded, "G+0x2ABE bit 0x40 is reported before a fetch cache miss");
    h.fallback(kDirty, both(tagMiss, both(word(kNoPixel, 0), word(kMode, 4))), std::nullopt, IndexedBufferFallback::DirtyMode, "a mode toggle is reported before a fetch cache miss");
    h.fallback(kDirty, both(tagMiss, both(word(kGraphics + 0x2ABC, 0x40000000), word(kFlags, 0x20))), std::nullopt, IndexedBufferFallback::DirtyZPrepass, "the Z prepass guard is reported before a fetch cache miss");

    // Without dirty bit 0x80000 the cache is not consulted.
    h.consumed(0x00020000, tagMiss, std::nullopt, "without dirty bit 0x80000 a fetch cache miss is consumed");
    h.consumed(0x00020000, word(kGraphics + 0x2E2C, kUnreadable), std::nullopt, "without dirty bit 0x80000 the declaration is not read");
    h.consumed(0x00100000, both(tagMiss, word(kMode, 0xFFFFFFFC)), std::nullopt, "dirty bit 0x100000 alone does not consult the fetch cache");
    // Other dirty bits do not hide the cache test.
    h.fallback(0x001E0000, both(tagMiss, word(kMode, 4)), std::nullopt, IndexedBufferFallback::DirtyVertexFetch, "dirty bit 0x80000 among others consults the fetch cache");
}

// Stack/device reach of at least 0x400 bytes distinguishes requireFrameEdges
// from stack_overlap.
template <typename Consumed>
void requireStackEdges(const char* name, std::uint32_t g, std::uint32_t span, std::uint32_t above, Consumed&& consumed)
{
    const auto expect = [&](std::uint32_t limit, std::uint32_t r1, bool want, const char* what)
    {
        const auto message = std::string(name) + ": " + what + std::format(" (limit {:#x}, r1 {:#x})", limit, r1);
        UNSCOPED_INFO(message.c_str());
        REQUIRE(consumed(limit, r1) == want);
    };
    UNSCOPED_INFO("the fixture device leaves room below it for the edge cases");
    REQUIRE(g > above + 0x400);
    expect(g - above - 0x400, g - above, true, "a reach ending exactly at G is consumed");
    expect(g - above - 0x400, g - above + 1, false, "a reach one byte into the device words is refused");
    expect(g + span, g + span + 0x400, true, "a reach starting exactly at the end of the device words is consumed");
    expect(g + span - 1, g + span + 0x400, false, "a reach starting on the last device byte is refused");
    expect(g + 0x20, g + 0x600, false, "a stack inside the device words is refused");
    expect(g - 0x400, g + span + 0x400, false, "a stack over the device words is refused");
}

// The no-overflow domain (stack_guard.h): the bytes between the limit and r1 must hold the entry function's own
// frame, `frame`. Exactly the frame is consumed, one byte short is refused, and r1 at the limit (the prologue
// saves would store below the limit) is refused, with no other word in the reach.
template <typename Consumed>
void requireFrameEdges(const char* name, std::uint32_t frame, Consumed&& consumed)
{
    const auto expect = [&](std::uint32_t limit, bool want, const char* what)
    {
        const auto message = std::string(name) + ": " + what + std::format(" (limit {:#x}, r1 {:#x})", limit, kStack);
        UNSCOPED_INFO(message.c_str());
        REQUIRE(consumed(limit, kStack) == want);
    };
    expect(kStack - frame, true, "exactly the frame between the limit and r1 is consumed");
    expect(kStack - frame + 1, false, "one byte short of the frame is refused");
    expect(kStack - 4, false, "a word between the limit and r1 is refused");
    expect(kStack, false, "r1 at the limit is refused");
}

// The edges of the reach against one pointed object [address, address + bytes): the reach ending where it starts
// is clear, one byte further is refused, and the reach starting where it ends is clear, one byte earlier refused.
// The reach is the entry function's `frame` bytes below r1, the least the call may have.
template <typename Consumed>
void requireObjectEdges(const char* name, std::uint32_t address, std::uint32_t bytes, std::uint32_t above, std::uint32_t frame, Consumed&& consumed)
{
    const auto expect = [&](std::uint32_t limit, std::uint32_t r1, bool want, const char* what)
    {
        const auto message = std::string(name) + ": " + what + std::format(" (limit {:#x}, r1 {:#x})", limit, r1);
        UNSCOPED_INFO(message.c_str());
        REQUIRE(consumed(limit, r1) == want);
    };
    expect(address - above - frame, address - above, true, "a reach ending at the object is clear");
    expect(address - above - frame, address - above + 1, false, "a reach one byte into the object is refused");
    expect(address + bytes, address + bytes + frame, true, "a reach starting after the object is clear");
    expect(address + bytes - 1, address + bytes + frame, false, "a reach starting on the object's last byte is refused");
}

std::vector<std::uint8_t> dirtyExit(std::vector<std::uint8_t> memory, bool rearm)
{
    for (std::uint32_t offset = 0; offset < 40; offset += 4)
        store(memory.data(), kGraphics + offset, 0);
    if (rearm)
        store(memory.data(), kGraphics + 28, 1);
    return memory;
}

void placeReservation(std::uint8_t* memory, std::uint32_t g = kGraphics)
{
    store(memory, g + 0x34, 0x100000);
    store(memory, g + 0x38, 0x100000);
    store(memory, g + 0x34CC, 0x7C00);
    store(memory, 0x7C00 + 152, 0x20000);
    store(memory, 0x7C00 + 156, 0x20000);
    store(memory, g + 0x3A58, 0x100000);
    store(memory, g + 0x33CC, 0x100000);
}

struct DirtyReplayRun
{
    bool                                                 consumed = false;
    std::vector<std::uint8_t>                            before, after;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> writes;
#if REREVVED_DEVELOPER
    IndexedBufferConsumeCounts buffer;
    UserPointerConsumeCounts   up;
#endif
};

thread_local std::optional<std::uint32_t>                         dirtyUnreadable, dirtyUnwritable;
thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> dirtyStores;

// The consume of one IndexedBuffer root the scene lane began: the lane keeps the root and the hook's own
// consume then runs on it, as on a root the scope began. A refusal leaves Original to run under the same root.
bool laneConsume(std::uint8_t* base, const PPCContext& ctx)
{
    NativeDrawToken token;
    UNSCOPED_INFO("the lane opens its root");
    REQUIRE(OpenNativeLaneRoot(ctx, base, token) == NativeLaneOpen::Opened);
    NoteNativeLaneTaken();
    const NativeDrawScope scope(NativeDrawScope::Adopt{}, token, ctx);
    return ConsumeIndexedBuffer(scope, ctx, false);
}

// Drive the real consume without calling the fixture Original on refusal; `viaLane` begins the root as the
// scene lane does.
DirtyReplayRun runDirtyReplay(NativeDrawHook hook, const std::function<void(std::vector<std::uint8_t>&)>& adjust = {}, bool noWriter = false, const std::function<void(PPCContext&)>& adjustContext = {}, bool viaLane = false)
{
    const DrawConsumeCvars cvars(true);
    ringStubsValidatedDevice.store(kGraphics);
    ringStubsActive.store(true);
    DEV_DO(TakeIndexedBufferConsumeCounts());
    DEV_DO(TakeUserPointerConsumeCounts());
    auto config = skipConfig();
    config.read = +[](const std::uint8_t* base, std::uint32_t address, std::uint32_t& value)
    {
        return (!dirtyUnreadable || address != *dirtyUnreadable) && readFixture(base, address, value);
    };
    config.writable = +[](const std::uint8_t* base, std::uint32_t address, std::uint32_t bytes)
    {
        return (!dirtyUnwritable || !(address <= *dirtyUnwritable && std::uint64_t{ address } + bytes > *dirtyUnwritable)) && writableFixture(base, address, bytes);
    };
    config.write = +[](const std::uint8_t* base, std::uint32_t address, std::uint32_t value)
    {
        dirtyStores.emplace_back(address, value);
        return writeFixture(base, address, value);
    };
    if (noWriter)
        config.write = nullptr;
    config.splitWorker = viaLane;
    ScopedDispatcher dispatcher(std::move(config));
    DirtyReplayRun   run;
    run.after = guestMemory();
    placeReservation(run.after.data());
    store(run.after.data(), kGraphics + 0x30, 0x6000);
    store(run.after.data(), kGraphics + 0x2E38, 4U << 24);
    store(run.after.data(), kStack + 84, 16);
    if (adjust)
        adjust(run.after);
    run.before = run.after;
    auto ctx   = entry(0x8250C768);
    ctx.r5.u64 = 3;
    if (hook == NativeDrawHook::NonindexedUp)
        ctx.r7.u64 = 16;
    if (adjustContext)
        adjustContext(ctx);
    dirtyStores.clear();
    install(dispatcher);
    if (viaLane)
        run.consumed = laneConsume(run.after.data(), ctx);
    else
    {
        const NativeDrawScope scope(hook, ctx, run.after.data());
        run.consumed = hook == NativeDrawHook::IndexedBuffer ? ConsumeIndexedBuffer(scope, ctx, false) : ConsumeUserPointer(hook == NativeDrawHook::IndexedUp ? UserPointerWrapper::IndexedUp : UserPointerWrapper::NonindexedUp, scope, ctx, false);
    }
    remove();
    run.writes = dirtyStores;
#if REREVVED_DEVELOPER
    run.buffer = TakeIndexedBufferConsumeCounts();
    run.up     = TakeUserPointerConsumeCounts();
#endif
    ringStubsActive.store(false);
    ringStubsValidatedDevice.store(0);
    return run;
}

void placeNullPool(std::vector<std::uint8_t>& memory)
{
    store(memory.data(), kGraphics + 0x34CC, 0);
    store(memory.data(), kGraphics + 0x2A90, 0x5800);
    store(memory.data(), kGraphics + 0x3A44, 0x6200);
    store(memory.data(), kGraphics + 0x3A3C, 0x6800);
    store(memory.data(), kGraphics + 0x3A48, 0);
    store(memory.data(), 0x5804, 0);
}

void testDrawDirtyReplay()
{
#if REREVVED_DEVELOPER
    IndexedBufferConsumeCounts totalBuffer;
    UserPointerConsumeCounts   totalUp;
#endif

    struct Witness
    {
        std::uint32_t offset;
        std::uint64_t bits;
    };

    constexpr std::array<Witness, 6> witnesses{ { { 0, 0x8000000000000001ULL }, { 8, 0x8000000000000001ULL }, { 16, 0x800 }, { 24, 0x0040000000000000ULL }, { 32, 0x2000000000ULL }, { 16, 0x80000 } } };
    for (const auto hook : { NativeDrawHook::IndexedBuffer, NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
    {
        for (unsigned gate = 0; gate < 4; ++gate)
        {
            for (const auto witness : witnesses)
            {
                const auto run = runDirtyReplay(hook, [&](std::vector<std::uint8_t>& memory)
                                                {
                                                    store(memory.data(), kGraphics + witness.offset, static_cast<std::uint32_t>(witness.bits >> 32));
                                                    store(memory.data(), kGraphics + witness.offset + 4, static_cast<std::uint32_t>(witness.bits));
                                                    if (witness.bits == 0x80000)
                                                        store(memory.data(), kGraphics + 0x3198, 0);
                                                    if (gate & 1)
                                                    {
                                                        store(memory.data(), kGraphics + 0x2ABC, 0x21000000);
                                                        store(memory.data(), kGraphics + 0x33B0, 1);
                                                    }
                                                    if (gate & 2)
                                                        store(memory.data(), kGraphics + 0x14, load(memory.data(), kGraphics + 0x14) | 0x20000);
                                                });
#if REREVVED_DEVELOPER
                totalBuffer.consumed += run.buffer.consumed;
                totalBuffer.consumedTiled += run.buffer.consumedTiled;
                totalBuffer.consumedDirty += run.buffer.consumedDirty;
                totalUp.consumedTiled += run.up.consumedTiled;
                for (std::size_t slot = 0; slot < 2; ++slot)
                {
                    totalUp.consumed[slot] += run.up.consumed[slot];
                    totalUp.fallback[slot][static_cast<std::size_t>(UserPointerFallback::Reservation)] += run.up.fallback[slot][static_cast<std::size_t>(UserPointerFallback::Reservation)];
                }
#endif
                const bool unknown = hook != NativeDrawHook::IndexedBuffer && (gate & 2);
                UNSCOPED_INFO("dirty replay: each family/gate/witness has the established outcome");
                REQUIRE(run.consumed != unknown);
                if (unknown)
                {
                    UNSCOPED_INFO("an unknown UP reservation refuses without partial stores");
                    REQUIRE((run.after == run.before && run.writes.empty()));
#if REREVVED_DEVELOPER
                    const auto slot = hook == NativeDrawHook::IndexedUp ? 0 : 1;
                    UNSCOPED_INFO("unknown reservation has its own census reason");
                    REQUIRE(run.up.fallback[slot][static_cast<std::size_t>(UserPointerFallback::Reservation)] == 1);
#endif
                    continue;
                }
                const bool up = hook != NativeDrawHook::IndexedBuffer;
                UNSCOPED_INFO("dirty replay leaves exactly Original's five qwords and preserves all other bytes");
                REQUIRE(run.after == dirtyExit(run.before, up));
                std::vector<std::pair<std::uint32_t, std::uint32_t>> expected;
                for (std::uint32_t offset = 0; offset < 40; offset += 4)
                    expected.emplace_back(kGraphics + offset, 0);
                if (up)
                {
                    expected.emplace_back(kGraphics + 24, 0);
                    expected.emplace_back(kGraphics + 28, 1);
                }
                UNSCOPED_INFO("dirty replay stores both halves in Original order before the UP rearm");
                REQUIRE(run.writes == expected);
#if REREVVED_DEVELOPER
                if (up)
                {
                    const auto slot = hook == NativeDrawHook::IndexedUp ? 0 : 1;
                    UNSCOPED_INFO("UP replay preserves family and tiled census counts");
                    REQUIRE((run.up.consumed[slot] == 1 && run.up.consumedTiled == (gate & 1)));
                }
                else
                {
                    UNSCOPED_INFO("IndexedBuffer replay preserves census subsets");
                    REQUIRE((run.buffer.consumed == 1 && run.buffer.consumedTiled == (gate & 1) && run.buffer.consumedDirty == ((gate & 2) || witness.bits == 0x80000)));
                }
#endif
            }
        }
    }
#if REREVVED_DEVELOPER
    UNSCOPED_INFO("the dirty replay matrix census covers every family/gate/witness once");
    REQUIRE((totalBuffer.consumed == 24 && totalBuffer.consumedTiled == 12 && totalBuffer.consumedDirty == 14 &&
             totalUp.consumed[0] == 12 && totalUp.consumed[1] == 12 && totalUp.consumedTiled == 12 &&
             totalUp.fallback[0][static_cast<std::size_t>(UserPointerFallback::Reservation)] == 12 &&
             totalUp.fallback[1][static_cast<std::size_t>(UserPointerFallback::Reservation)] == 12));
    std::cout << "dirty replay census:" << FormatIndexedBufferConsumeCounts(totalBuffer) << FormatUserPointerConsumeCounts(totalUp) << '\n';
#endif
}

void testDrawDirtyPreflight()
{
    for (const auto hook : { NativeDrawHook::IndexedBuffer, NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
    {
        for (std::uint32_t offset = 0; offset < 40; offset += 4)
        {
            for (const bool unreadable : { false, true })
            {
                (unreadable ? dirtyUnreadable : dirtyUnwritable) = kGraphics + offset;
                const auto run                                   = runDirtyReplay(hook);
                dirtyUnreadable.reset();
                dirtyUnwritable.reset();
                UNSCOPED_INFO("every failed dirty destination preflight refuses before the first store");
                REQUIRE((!run.consumed && run.after == run.before && run.writes.empty()));
            }
        }
        const auto noWriter = runDirtyReplay(hook, {}, true);
        UNSCOPED_INFO("a missing writer refuses without dirty stores");
        REQUIRE((!noWriter.consumed && noWriter.after == noWriter.before && noWriter.writes.empty()));
        for (const auto offset : { 0x34U, 0x38U })
        {
            if (hook == NativeDrawHook::IndexedBuffer)
                continue;
            const auto run = runDirtyReplay(hook, [=](std::vector<std::uint8_t>& memory)
                                            {
                                                store(memory.data(), kGraphics + offset, 0x6000);
                                                store(memory.data(), kGraphics + 0x14, 0x800);
                                            });
            UNSCOPED_INFO("a dirty flush without ring capacity refuses the UP reservation");
            REQUIRE((!run.consumed && run.after == run.before && run.writes.empty()));
        }
    }
    for (const auto hook : { NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
    {
        // G18 bit 0 costs IndexedUp 12 words; NonindexedUp clears it at 0x826A2BA8.
        for (const auto offset : { 0x34U, 0x38U })
        {
            const auto boundary = runDirtyReplay(hook, [=](std::vector<std::uint8_t>& memory)
                                                 {
                                                     store(memory.data(), kGraphics + 0x1C, 1);
                                                     store(memory.data(), kGraphics + offset, 0x6000 + (offset == 0x34 ? 48 : 0));
                                                 });
            UNSCOPED_INFO("only NonindexedUp removes incoming G18 bit 0 from the flush bound at either ring limit");
            REQUIRE(boundary.consumed == (hook == NativeDrawHook::NonindexedUp));
            UNSCOPED_INFO("a ring boundary preserves the exact dirty replay outcome");
            REQUIRE(boundary.after == (boundary.consumed ? dirtyExit(boundary.before, true) : boundary.before));
        }
        // ADD88's null-VS return leaves G10 available to AC8C8's mask test.
        for (const auto targets : { 0U, 16U, 17U })
        {
            for (const bool fits : { false, true })
            {
                const auto masked = runDirtyReplay(hook, [=](std::vector<std::uint8_t>& memory)
                                                   {
                                                       store(memory.data(), kGraphics + 0x14, 0x80000);
                                                       store(memory.data(), kGraphics + 0x2C, 0x80000);
                                                       store(memory.data(), kGraphics + 0x3198, 0);
                                                       store(memory.data(), kGraphics + 0x31CC, targets);
                                                       store(memory.data(), kGraphics + 0x38, 0x6000 + 4 * (32 + 5 * targets) - (fits ? 0 : 1));
                                                   });
                UNSCOPED_INFO("a null-VS shader branch still proves AC8C8 capacity and target bounds");
                REQUIRE(masked.consumed == (fits && targets <= 16));
                UNSCOPED_INFO("the null-VS branch preserves exact replay or refuses before stores");
                REQUIRE(masked.after == (masked.consumed ? dirtyExit(masked.before, true) : masked.before));
            }
        }
        const auto failure = runDirtyReplay(hook, [](std::vector<std::uint8_t>& memory)
                                            {
                                                store(memory.data(), kGraphics + 0x2ABC, 0x00200000);
                                                store(memory.data(), kGraphics + 0x1C, 1);
                                            });
        UNSCOPED_INFO("UP allocation failure stays Original and does not guess the success rearm");
        REQUIRE((!failure.consumed && failure.after == failure.before && failure.writes.empty()));
        const auto secondTake = runDirtyReplay(hook, [](std::vector<std::uint8_t>& memory)
                                               {
                                                   store(memory.data(), kGraphics + 0x3A54, 0);
                                                   store(memory.data(), kGraphics + 0x3A58, 48);
                                               });
        UNSCOPED_INFO("IndexedUp proves both reservations; NonindexedUp takes only one");
        REQUIRE(secondTake.consumed == (hook == NativeDrawHook::NonindexedUp));
        if (!secondTake.consumed)
        {
            UNSCOPED_INFO("a failed second reservation proof leaves no first-take stores");
            REQUIRE((secondTake.writes.empty() && secondTake.after == secondTake.before));
        }
        const auto tileGrowth = runDirtyReplay(hook, [](std::vector<std::uint8_t>& memory)
                                               {
                                                   store(memory.data(), kGraphics + 0x2ABC, 0x21000000);
                                                   store(memory.data(), kGraphics + 0x33B0, 1);
                                                   store(memory.data(), kGraphics + 0x33C8, 0x6400);
                                                   store(memory.data(), kGraphics + 0x33CC, 0x640F);
                                               });
        UNSCOPED_INFO("unknown tile-list growth refuses before dirty replay");
        REQUIRE((!tileGrowth.consumed && tileGrowth.writes.empty() && tileGrowth.after == tileGrowth.before));
        const auto nullSuccess = runDirtyReplay(hook, placeNullPool);
        UNSCOPED_INFO("a proved null-pool reservation rearms G18 exactly");
        REQUIRE((nullSuccess.consumed && nullSuccess.after == dirtyExit(nullSuccess.before, true)));
        const auto nullWait = runDirtyReplay(hook, [&](std::vector<std::uint8_t>& memory)
                                             {
                                                 placeNullPool(memory);
                                                 store(memory.data(), 0x5804, 2);
                                             });
        UNSCOPED_INFO("a null-pool wait stays Original without partial dirty stores");
        REQUIRE((!nullWait.consumed && nullWait.writes.empty() && nullWait.after == nullWait.before));
    }
}

// A root the scene lane began is consumed by the hook's own consume: the verdict, the dirty clear preflight,
// the stores and the counts equal those of a root the scope began, on the dirty replay matrix and on refusals.
void testSceneLaneConsume()
{
    using Adjust = std::function<void(std::vector<std::uint8_t>&)>;

    struct Witness
    {
        std::uint32_t offset;
        std::uint64_t bits;
    };

    constexpr std::array<Witness, 6> witnesses{ { { 0, 0x8000000000000001ULL }, { 8, 0x8000000000000001ULL }, { 16, 0x800 }, { 24, 0x0040000000000000ULL }, { 32, 0x2000000000ULL }, { 16, 0x80000 } } };

    std::vector<std::pair<std::string, Adjust>> shapes;
    shapes.emplace_back("clean", Adjust{});
    for (unsigned gate = 0; gate < 4; ++gate)
        for (const auto witness : witnesses)
            shapes.emplace_back(std::format("gate {} witness {:#x} at {}", gate, witness.bits, witness.offset), [=](std::vector<std::uint8_t>& memory)
                                {
                                    store(memory.data(), kGraphics + witness.offset, static_cast<std::uint32_t>(witness.bits >> 32));
                                    store(memory.data(), kGraphics + witness.offset + 4, static_cast<std::uint32_t>(witness.bits));
                                    if (witness.bits == 0x80000)
                                        store(memory.data(), kGraphics + 0x3198, 0);
                                    if (gate & 1)
                                    {
                                        store(memory.data(), kGraphics + 0x2ABC, 0x21000000);
                                        store(memory.data(), kGraphics + 0x33B0, 1);
                                    }
                                    if (gate & 2)
                                        store(memory.data(), kGraphics + 0x14, load(memory.data(), kGraphics + 0x14) | 0x20000);
                                });
    shapes.emplace_back("a tiled root with its bracket closed", [](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, 0x21000000);
                            store(memory.data(), kGraphics + 0x33B0, 0);
                        });
    shapes.emplace_back("a dirty root with the recorded shader flag", [](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x14, 0x20000);
                            store(memory.data(), kGraphics + 0x2ABC, 0x4000);
                        });
    shapes.emplace_back("a tiled root with unknown tile-list growth", [](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, 0x21000000);
                            store(memory.data(), kGraphics + 0x33B0, 1);
                            store(memory.data(), kGraphics + 0x33C8, 0x6400);
                            store(memory.data(), kGraphics + 0x33CC, 0x640F);
                        });

    const auto same = [](const DirtyReplayRun& lane, const DirtyReplayRun& chain)
    {
        bool equal = lane.consumed == chain.consumed && lane.before == chain.before && lane.after == chain.after && lane.writes == chain.writes;
#if REREVVED_DEVELOPER
        equal = equal && lane.buffer.consumed == chain.buffer.consumed && lane.buffer.consumedTiled == chain.buffer.consumedTiled && lane.buffer.consumedDirty == chain.buffer.consumedDirty;
#endif
        return equal;
    };
    unsigned consumed = 0, refused = 0;
    for (const auto& [name, adjust] : shapes)
    {
        const auto chain = runDirtyReplay(NativeDrawHook::IndexedBuffer, adjust);
        const auto lane  = runDirtyReplay(NativeDrawHook::IndexedBuffer, adjust, false, {}, true);
        UNSCOPED_INFO("the lane's consume equals the chain's: " + name);
        REQUIRE(same(lane, chain));
        (chain.consumed ? consumed : refused) += 1;
    }
    UNSCOPED_INFO("the matrix holds consumed and refused roots");
    REQUIRE((consumed >= 24 && refused >= 2));

    // A destination the preflight refuses stores nothing, as in the chain.
    for (std::uint32_t offset = 0; offset < 40; offset += 4)
    {
        dirtyUnwritable  = kGraphics + offset;
        const auto chain = runDirtyReplay(NativeDrawHook::IndexedBuffer);
        const auto lane  = runDirtyReplay(NativeDrawHook::IndexedBuffer, {}, false, {}, true);
        dirtyUnwritable.reset();
        UNSCOPED_INFO("an unwritable dirty destination refuses before the first store");
        REQUIRE((same(lane, chain) && !lane.consumed && lane.writes.empty() && lane.after == lane.before));
    }
}

// What the lane's root does on the dispatcher: opens only for a dispatcher that serves it, leaves the thread
// as it was when aborted, and posts its hit as a chain root does, finishing it inline when the worker has no
// room.
void testSceneLaneRoot()
{
    constexpr std::uint32_t kCaller    = 0x8250C768;
    auto                    memory     = guestMemory();
    const auto              laneConfig = []
    {
        auto config        = skipConfig();
        config.splitWorker = true;
        config.write       = writeFixture;
        config.writable    = writableFixture;
        return config;
    };
    const auto open = [&](NativeDrawToken& token)
    {
        auto ctx = entry(kCaller);
        return OpenNativeLaneRoot(ctx, memory.data(), token);
    };

    // No dispatcher, or one without the split worker or the stores, does not open.
    {
        NativeDrawToken token;
        UNSCOPED_INFO("with no dispatcher the lane is off");
        REQUIRE(open(token) == NativeLaneOpen::Off);
        REQUIRE(token.generation == 0);
    }
    for (const unsigned missing : { 0U, 1U, 2U })
    {
        auto config = laneConfig();
        if (missing == 0)
            config.splitWorker = false;
        else if (missing == 1)
            config.write = nullptr;
        else
            config.writable = nullptr;
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        NativeDrawToken token;
        UNSCOPED_INFO("a dispatcher without the split worker or a store is not served");
        REQUIRE(open(token) == NativeLaneOpen::Off);
        remove();
    }

    // A root is open once; an abort restores the thread.
    {
        ScopedDispatcher dispatcher(laneConfig());
        install(dispatcher);
        store(memory.data(), kGraphics + 0x3198, 0x2A00);
        store(memory.data(), kGraphics + 0x3194, 0x2B00);
        store(memory.data(), kGraphics + 0x2E2C, 0x2C00);
        for (int round = 0; round < 2; ++round)
        {
            NativeDrawToken token;
            UNSCOPED_INFO("the lane opens a root on an idle thread");
            REQUIRE(open(token) == NativeLaneOpen::Opened);
            NativeDrawToken second;
            UNSCOPED_INFO("a root already open on the thread is not nested in");
            REQUIRE(open(second) == NativeLaneOpen::Busy);
            UNSCOPED_INFO("the shader words are the guest's as read at the open");
            const auto& submission = NativeLaneSubmission();
            REQUIRE((submission.stateRead && submission.vertexShader == 0x2A00 && submission.pixelShader == 0x2B00 && submission.declaration == 0x2C00));
            AbortNativeLaneRoot(token);
        }
        UNSCOPED_INFO("an aborted lane root numbers nothing");
        REQUIRE(dispatcher.NumberedThrough() == 0);
        // The thread takes a chain root as if no lane root had opened.
        auto ctx = entry(kCaller);
        sub_826A39F8(ctx, memory.data());
        DrainNativeDraws();
        UNSCOPED_INFO("the chain's root is the first the dispatcher numbers");
        REQUIRE(dispatcher.NumberedThrough() == 1);
        remove();
    }

    // The diagnostic options make the lane decline.
    {
        const auto declines = [&](const char* name, auto&& configure)
        {
            auto config = laneConfig();
            configure(config);
            ScopedDispatcher dispatcher(std::move(config));
            install(dispatcher);
            NativeDrawToken token;
            UNSCOPED_INFO(std::string("the lane declines with ") + name);
            REQUIRE(open(token) == NativeLaneOpen::Diagnostics);
            remove();
        };
        declines("the shadow record", [](NativeDrawDispatchConfig& config)
                 {
                     config.shadowRecord = true;
                 });
        declines("the dirty clear verify", [](NativeDrawDispatchConfig& config)
                 {
                     config.dirtyClearBlockVerify = true;
                 });
        // The census does not: an opened lane root is counted as the chain counts a root.
        EnableNativeDrawCensus(true);
        static_cast<void>(TakeNativeDrawCensus());
        ScopedDispatcher dispatcher(laneConfig());
        install(dispatcher);
        NativeDrawToken token;
        UNSCOPED_INFO("with the census on the lane opens");
        REQUIRE(open(token) == NativeLaneOpen::Opened);
        AbortNativeLaneRoot(token);
        const auto    census = TakeNativeDrawCensus();
        const auto    h      = static_cast<std::size_t>(NativeDrawHook::IndexedBuffer);
        std::uint64_t tiled  = census.unread[h];
        for (const auto count : census.tile[h])
            tiled += count;
        EnableNativeDrawCensus(false);
        UNSCOPED_INFO("the census counts the lane root once, with its tiling byte or as unread");
        REQUIRE(census.roots[h] == 1);
        REQUIRE(tiled == 1);
        remove();
    }

    // A lane root's hit is posted to the worker, or finished inline when the queue has no room, and
    // every hit is recorded once, in order.
    {
        struct Seen
        {
            std::mutex                 mutex;
            std::vector<std::uint64_t> sequences;
            std::latch                 entered{ 1 };
            std::binary_semaphore      release{ 0 };
            std::atomic<unsigned>      began{ 0 };
            unsigned                   offGuest = 0;
            std::thread::id            guest    = std::this_thread::get_id();
        };

        const auto seen          = std::make_shared<Seen>();
        auto       config        = laneConfig();
        config.sequencerCapacity = 1;
        config.hitBegan          = [seen](const NativeDrawSubmission&, NativeDrawHit&)
        {
            // The first hit holds the worker until released.
            if (seen->began.fetch_add(1) == 0)
            {
                seen->entered.count_down();
                seen->release.acquire();
            }
        };
        config.hitRecorded = [seen](const NativeDrawSubmission& submission, NativeDrawHit&, std::optional<NativeDrawReason>)
        {
            std::lock_guard lock(seen->mutex);
            seen->sequences.push_back(submission.sequence);
            seen->offGuest += std::this_thread::get_id() != seen->guest;
        };
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        // Whether the root's end posted its hit to the worker, from the split counters a chain root moves.
        const auto laneRoot = [&]
        {
            auto            ctx = entry(kCaller);
            NativeDrawToken token;
            REQUIRE(OpenNativeLaneRoot(ctx, memory.data(), token) == NativeLaneOpen::Opened);
            NoteNativeLaneTaken();
            const auto posted = NativeDrawSplitSnapshot().posted;
            {
                const NativeDrawScope scope(NativeDrawScope::Adopt{}, token, ctx);
                static_cast<void>(StageNativeDrawHit());
                PublishNativeDrawHit();
            }
            return NativeDrawSplitSnapshot().posted == posted + 1;
        };
        const auto before = NativeDrawSplitSnapshot();
        UNSCOPED_INFO("the first root's hit is posted");
        REQUIRE(laneRoot());
        seen->entered.wait();
        UNSCOPED_INFO("the second root's hit waits in the queue");
        REQUIRE(laneRoot());
        std::thread opener([&]
                           {
                               std::this_thread::sleep_for(50ms);
                               seen->release.release();
                           });
        const bool  third = laneRoot();
        opener.join();
        UNSCOPED_INFO("the third root's hit finds no room and is finished inline");
        REQUIRE(!third);
        remove();
        const auto      after = NativeDrawSplitSnapshot();
        const auto      full  = static_cast<std::size_t>(NativeDrawSplitDecline::QueueFull);
        std::lock_guard lock(seen->mutex);
        UNSCOPED_INFO("every hit was recorded once in order, two of them on the worker");
        REQUIRE((seen->sequences.size() == 3 && std::ranges::is_sorted(seen->sequences) && seen->offGuest == 2));
        UNSCOPED_INFO("the posted and inline hits are counted as a chain root's are");
        REQUIRE((after.posted - before.posted == 2 && after.inlined[full] - before.inlined[full] == 1));
    }
}

NativeDrawDispatchConfig sceneLaneConfig()
{
    auto config        = skipConfig();
    config.splitWorker = true;
    config.write       = writeFixture;
    config.writable    = writableFixture;
    return config;
}

// Installing, removing and giving the dispatcher a lane move the scene input epoch
// (scene_input_epoch.h), which the lane's remembered checks name.
void testSceneInputEpochDevice()
{
    int        parts = 0;
    const auto moves = [](const char* what, const auto& change)
    {
        const auto epoch = SceneInputEpoch();
        const auto bumps = SceneInputBumps(SceneInputSource::Device);
        change();
        UNSCOPED_INFO(what);
        REQUIRE((SceneInputEpoch() > epoch && SceneInputBumps(SceneInputSource::Device) > bumps));
    };
    ScopedDispatcher dispatcher(sceneLaneConfig());
    moves("a dispatcher installed", [&]
          {
              install(dispatcher);
          });
    moves("lane parts published", [&]
          {
              dispatcher.SetLane(&parts);
          });
    moves("lane parts withdrawn", [&]
          {
              dispatcher.SetLane(nullptr);
          });
    moves("a dispatcher removed", [&]
          {
              remove();
          });
}

// The lane's parts are read through the dispatcher the root pins: published on it, swapped, withdrawn, and
// never left behind by a refused open.
void testSceneLaneParts()
{
    constexpr std::uint32_t kCaller = 0x8250C768;
    auto                    memory  = guestMemory();
    int                     partsA = 0, partsB = 0;
    const auto              open = [&](NativeDrawToken& token, const void*& lane, std::uint8_t* base)
    {
        auto ctx = entry(kCaller);
        lane     = &partsB;
        return OpenNativeLaneRoot(ctx, base, token, &lane);
    };

    ScopedDispatcher dispatcher(sceneLaneConfig());
    install(dispatcher);
    const void*     lane = nullptr;
    NativeDrawToken token;
    UNSCOPED_INFO("a dispatcher with no published parts does not open, and names none");
    REQUIRE(open(token, lane, memory.data()) == NativeLaneOpen::Off);
    REQUIRE(lane == nullptr);
    dispatcher.SetLane(&partsA);
    UNSCOPED_INFO("the published parts are the root's");
    REQUIRE(open(token, lane, memory.data()) == NativeLaneOpen::Opened);
    REQUIRE(lane == &partsA);
    AbortNativeLaneRoot(token);
    dispatcher.SetLane(&partsB);
    UNSCOPED_INFO("a swap is seen by the next root");
    REQUIRE(open(token, lane, memory.data()) == NativeLaneOpen::Opened);
    REQUIRE(lane == &partsB);
    AbortNativeLaneRoot(token);
    dispatcher.SetLane(nullptr);
    UNSCOPED_INFO("withdrawn parts decline");
    REQUIRE(open(token, lane, memory.data()) == NativeLaneOpen::Off);
    REQUIRE(lane == nullptr);
    UNSCOPED_INFO("a root that never opened holds no reference on the dispatcher, which removes promptly");
    remove();

    // A refused open for a diagnostic leaves no reference either.
    {
        auto config         = sceneLaneConfig();
        config.shadowRecord = true;
        ScopedDispatcher diagnosed(std::move(config));
        diagnosed.SetLane(&partsA);
        install(diagnosed);
        UNSCOPED_INFO("a diagnostic declines even with parts published");
        REQUIRE(open(token, lane, memory.data()) == NativeLaneOpen::Diagnostics);
        remove();
    }

    // Another dispatcher carries its own parts, and an opened root keeps its dispatcher's.
    {
        ScopedDispatcher other(sceneLaneConfig());
        other.SetLane(&partsB);
        install(other);
        REQUIRE(open(token, lane, memory.data()) == NativeLaneOpen::Opened);
        UNSCOPED_INFO("the root's parts are those of the dispatcher it pins");
        REQUIRE(lane == &partsB);
        AbortNativeLaneRoot(token);
        remove();
    }
}

// Sampled root timing (native_draw_profile.h): one root in kDrawProfileSampleEvery of each hook is timed, a
// stage holds the time between the marks that end it, and the build's class names the root.
void testDrawProfile()
{
    constexpr std::uint32_t kCaller = 0x8250C768;
    constexpr auto          kSample = kDrawProfileSampleEvery;
    const auto              samples = [](DrawProfileClass cls)
    {
        return SnapshotDrawProfile().classes[static_cast<std::size_t>(cls)].samples;
    };
    const auto stage = [](DrawProfileClass cls, DrawProfileStage which)
    {
        return SnapshotDrawProfile().classes[static_cast<std::size_t>(cls)].nanoseconds[static_cast<std::size_t>(which)];
    };

    // Each hook counts its own roots; a dropped root adds nothing.
    ResetDrawProfile();
    for (unsigned i = 1; i <= kSample; ++i)
    {
        DrawProfileBegin(1);
        UNSCOPED_INFO("only the sampled root of the hook is timed");
        REQUIRE(DrawProfileActive() == (i == kSample));
        if (i == kSample)
        {
            DrawProfileClassify(DrawProfileClass::UiHit);
            DrawProfileMark(DrawProfileStage::Lookup);
        }
        DrawProfileEnd();
    }
    UNSCOPED_INFO("the sampled root is counted once, in its class");
    REQUIRE((samples(DrawProfileClass::UiHit) == 1 && samples(DrawProfileClass::Other) == 0));
    for (unsigned i = 1; i <= kSample; ++i)
    {
        DrawProfileBegin(2);
        DrawProfileDrop();
    }
    UNSCOPED_INFO("a dropped root is not counted");
    REQUIRE((samples(DrawProfileClass::UiHit) == 1 && samples(DrawProfileClass::Other) == 0));
    UNSCOPED_INFO("a mark of a root that is not timed adds nothing");
    DrawProfileMark(DrawProfileStage::Build);
    REQUIRE(stage(DrawProfileClass::Other, DrawProfileStage::Build) == 0);

    // Count can finish within one clock tick. Do measurable work inside that stage on sampled roots.
    const auto numberOperation = [sequence = std::uint64_t{}]() mutable
    {
        if (DrawProfileActive())
            std::this_thread::sleep_for(2ms);
        return ++sequence;
    };

    // The chain's roots: the build's marks and class, and the root's end, in the sampled roots only.
    ResetDrawProfile();
    {
        unsigned classified    = 0;
        auto     config        = skipConfig();
        config.numberOperation = numberOperation;
        config.began           = [&](const NativeDrawSubmission&)
        {
            ++classified;
            if (!DrawProfileActive())
                return;
            std::this_thread::sleep_for(2ms);
            DrawProfileMark(DrawProfileStage::Lookup);
            if (classified <= 2 * kSample)
                DrawProfileClassify(DrawProfileClass::LeaderHit);
        };
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        auto memory = guestMemory();
        for (unsigned i = 0; i < 3 * kSample; ++i)
        {
            auto ctx = entry(kCaller);
            sub_826A39F8(ctx, memory.data());
        }
        remove();
    }
    UNSCOPED_INFO("every 64th root is timed and takes the class its build named, or Other");
    REQUIRE((samples(DrawProfileClass::LeaderHit) == 2 && samples(DrawProfileClass::Other) == 1 && samples(DrawProfileClass::UiHit) == 0));
    UNSCOPED_INFO("the stage holds the time its mark ended");
    REQUIRE(stage(DrawProfileClass::LeaderHit, DrawProfileStage::Lookup) >= 2 * 2'000'000);
    UNSCOPED_INFO("the root's end is timed after its build");
    REQUIRE(stage(DrawProfileClass::LeaderHit, DrawProfileStage::Count) > 0);

    // The lane's roots: a root the lane declines is not timed, one it keeps is, in the lane's class.
    ResetDrawProfile();
    {
        auto config            = sceneLaneConfig();
        config.numberOperation = numberOperation;
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        auto memory = guestMemory();
        for (unsigned i = 1; i <= kSample; ++i)
        {
            auto            ctx = entry(kCaller);
            NativeDrawToken token;
            REQUIRE(OpenNativeLaneRoot(ctx, memory.data(), token) == NativeLaneOpen::Opened);
            if (i < kSample)
            {
                AbortNativeLaneRoot(token);
                continue;
            }
            NoteNativeLaneTaken();
            const NativeDrawScope scope(NativeDrawScope::Adopt{}, token, ctx);
        }
        remove();
    }
    UNSCOPED_INFO("the 64th lane root the thread opened is timed from its open to its end, and the declined ones are not");
    REQUIRE((samples(DrawProfileClass::Lane) == 1 && samples(DrawProfileClass::Other) == 0));
    REQUIRE(stage(DrawProfileClass::Lane, DrawProfileStage::Count) > 0);
    ResetDrawProfile();
}

// The masks a lane root reads at its open join the producer's accumulator as a chain root's do, and a root
// begun before a break stages a keyframe that does not restart the chain.
void testSceneLaneMasks()
{
    constexpr std::uint32_t kCaller  = 0x8250C768;
    const std::uint64_t     top      = std::uint64_t{ 1 } << 63;
    auto                    memory   = guestMemory();
    const auto              setMasks = [&](HitDeltaMasks masks)
    {
        store(memory.data(), kGraphics + 0, std::uint32_t(masks.vertex >> 32));
        store(memory.data(), kGraphics + 4, std::uint32_t(masks.vertex));
        store(memory.data(), kGraphics + 8, std::uint32_t(masks.pixel >> 32));
        store(memory.data(), kGraphics + 12, std::uint32_t(masks.pixel));
    };
    auto config             = sceneLaneConfig();
    config.hitConstantDelta = true;
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    const HitDeltaMasks M1{ top >> 3, 0 }, M2{ 0, top >> 5 };

    // A lane root, its staged hit decision, and its decline.
    const auto laneRoot = [&](HitDeltaMasks masks, bool breakFirst = false)
    {
        setMasks(masks);
        auto            ctx = entry(kCaller);
        NativeDrawToken token;
        REQUIRE(OpenNativeLaneRoot(ctx, memory.data(), token) == NativeLaneOpen::Opened);
        const auto root = CurrentNativeDrawRoot();
        REQUIRE(root.hitDelta);
        if (breakFirst)
            root.hitDelta->producer.Break();
        const auto stage = root.hitDelta->producer.Next(std::this_thread::get_id(), kGraphics);
        AbortNativeLaneRoot(token);
        return stage;
    };

    auto stage = laneRoot(M1);
    UNSCOPED_INFO("the first hit after an install is a keyframe");
    REQUIRE((stage.kind == HitConstantKind::Full && stage.seq == 1));
    stage = laneRoot(M2);
    UNSCOPED_INFO("the next is a delta of the masks the root read at its open");
    REQUIRE((stage.kind == HitConstantKind::Delta && stage.masks == M2 && stage.seq == 2));

    // A root that declines leaves its masks pending, as the chain's root that follows it adds the same ones.
    {
        setMasks(M1);
        auto            ctx = entry(kCaller);
        NativeDrawToken token;
        REQUIRE(OpenNativeLaneRoot(ctx, memory.data(), token) == NativeLaneOpen::Opened);
        AbortNativeLaneRoot(token);
    }
    stage = laneRoot(M2);
    UNSCOPED_INFO("a declined root's masks are in the next hit's, once");
    REQUIRE((stage.kind == HitConstantKind::Delta && stage.masks == HitDeltaMasks{ M1.vertex | M2.vertex, M1.pixel | M2.pixel }));

    UNSCOPED_INFO("a root open across a chain break stages a keyframe");
    stage = laneRoot(M1, true);
    REQUIRE((stage.kind == HitConstantKind::Full && stage.seq != 0));
    UNSCOPED_INFO("and that keyframe does not restart the chain");
    stage = laneRoot(M1);
    REQUIRE(stage.kind == HitConstantKind::Full);
    stage = laneRoot(M1);
    REQUIRE(stage.kind == HitConstantKind::Delta);
    remove();
}

// A draw that nests inside a root the lane began folds into it, and the root ends once and normally, as a
// root the scope began does.
void testSceneLaneNested()
{
    constexpr std::uint32_t kCaller = 0x8250C768;
    auto                    memory  = guestMemory();
    ScopedDispatcher        dispatcher(sceneLaneConfig());
    install(dispatcher);

    const auto nest = [&](const PPCContext& ctx)
    {
        auto child = ctx;
        child.r1.u64 -= 0x40;
        child.lr = 0x826A3D00;
        sub_826A3048(child, memory.data());
    };
    const auto delta = [](const NativeDrawFrameCounters& after, const NativeDrawFrameCounters& before)
    {
        std::array<std::uint64_t, 3> out{ after.abandoned - before.abandoned, after.nested - before.nested, 0 };
        for (std::size_t i = 0; i < after.invocations.size(); ++i)
            out[2] += (after.invocations[i] - before.invocations[i]) * (i + 1);
        return out;
    };
    const auto chainRoot = [&]
    {
        auto                  ctx = entry(kCaller);
        const NativeDrawScope scope(NativeDrawHook::IndexedBuffer, ctx, memory.data());
        nest(ctx);
    };
    const auto laneRoot = [&]
    {
        auto            ctx = entry(kCaller);
        NativeDrawToken token;
        REQUIRE(OpenNativeLaneRoot(ctx, memory.data(), token) == NativeLaneOpen::Opened);
        NoteNativeLaneTaken();
        const NativeDrawScope scope(NativeDrawScope::Adopt{}, token, ctx);
        nest(ctx);
    };

    auto before = dispatcher.Totals();
    chainRoot();
    const auto chain = delta(dispatcher.Totals(), before);
    UNSCOPED_INFO("the nested draw folds into a chain root: counted, not abandoned");
    REQUIRE((chain[0] == 0 && chain[1] == 1));
    before = dispatcher.Totals();
    laneRoot();
    UNSCOPED_INFO("a lane root ends as a chain root does with the same nested draw");
    REQUIRE(delta(dispatcher.Totals(), before) == chain);
    UNSCOPED_INFO("the thread is free for the next root");
    laneRoot();
    remove();
}

void testUserPointerReservationCauses()
{
    using Cause  = UserPointerReservation;
    using Memory = std::vector<std::uint8_t>;

    struct Row
    {
        Cause                            cause;
        bool                             indexedUpOnly;
        std::function<void(Memory&)>     memory;
        std::function<void(PPCContext&)> context;
    };

    const auto indexCount = [](std::uint32_t count)
    {
        return [=](PPCContext& ctx)
        {
            ctx.r7.u64 = count;
        };
    };
    const std::vector<Row> rows{
        // A later condition also holds in the first four, pinning the first true one.
        { Cause::AllocatorFailed, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x2ABC, 0x00200000);
              store(m.data(), kGraphics + 0x14, 0x20000);
          },
          {} },
        { Cause::FlushTargetCount, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x14, 0x80000);
              store(m.data(), kGraphics + 0x2C, 0x80000);
              store(m.data(), kGraphics + 0x3198, 0);
              store(m.data(), kGraphics + 0x31CC, 17);
          },
          {} },
        { Cause::CursorMargin, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x30, 0xFFFFFF80);
          },
          {} },
        { Cause::SoftLimit, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x14, 0x800);
              store(m.data(), kGraphics + 0x34, 0x6000);
              store(m.data(), kGraphics + 0x38, 0x6000);
          },
          {} },
        { Cause::HardLimit, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x34, 0x6000);
          },
          {} },
        { Cause::TileList, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x2ABC, 0x21000000);
              store(m.data(), kGraphics + 0x33B0, 1);
              store(m.data(), kGraphics + 0x33C8, 0x6400);
              store(m.data(), kGraphics + 0x33CC, 0x640F);
          },
          {} },
        { Cause::PoolFields, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x34CC, 0xFFFFFF70);
          },
          {} },
        { Cause::PoolExtent, false, [](Memory& m)
          {
              store(m.data(), 0x7C00 + 152, 0);
          },
          {} },
        { Cause::ProgressAlias, false, [](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), kGraphics + 0x2A90, kGraphics);
          },
          {} },
        { Cause::VertexThreshold, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x3A58, 0);
          },
          {} },
        { Cause::IndexThreshold, true, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x3A58, 48);
          },
          {} },
        { Cause::VertexFixedUnderflow, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x3A44, 1);
          },
          {} },
        { Cause::IndexFixedUnderflow, true, {}, indexCount(0x20000) },
        { Cause::VertexFixedCandidate, false, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x3A44, 0x6064);
          },
          {} },
        { Cause::IndexFixedCandidate, true, {}, indexCount(0x1CFFF) },
        { Cause::VertexNullArithmetic, false, [](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), kGraphics + 0x3A44, 0xFFFFFFF0);
          },
          {} },
        { Cause::IndexNullArithmetic, true, [](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), kGraphics + 0x3A44, 0xFFFFFF00);
              store(m.data(), kGraphics + 0x3A3C, 0xFFFFFFF0);
          },
          indexCount(0x7F) },
        { Cause::VertexNullModel, false, [](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), kGraphics + 0x3A3C, 0x6100);
          },
          {} },
        { Cause::IndexNullModel, true, [](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), kGraphics + 0x3A3C, 0x6230);
          },
          {} },
        { Cause::VertexNullWait, false, [](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), 0x5804, 2);
          },
          {} },
        { Cause::IndexNullWait, true, [](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), kGraphics + 0x3A3C, 0x6230);
              store(m.data(), kGraphics + 0x3A4C, 0x100);
              store(m.data(), kGraphics + 0x3A50, 0x1000);
          },
          {} },
    };
    // A wrap and a shader-dirty flush refuse only on an admitted shader-dirty root, covered below.
    REQUIRE(rows.size() == kUserPointerReservationCount - 3);
    for (const auto& row : rows)
    {
        for (const auto hook : { NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
        {
            if (row.indexedUpOnly && hook != NativeDrawHook::IndexedUp)
                continue;
            const auto run = runDirtyReplay(hook, row.memory, false, row.context);
            UNSCOPED_INFO(std::format("reservation cause {}: Original runs and no guest store happens", static_cast<int>(row.cause)));
            REQUIRE((!run.consumed && run.writes.empty() && run.after == run.before));
#if REREVVED_DEVELOPER
            const auto               slot = hook == NativeDrawHook::IndexedUp ? 0U : 1U;
            UserPointerConsumeCounts expected;
            expected.fallback[slot][static_cast<std::size_t>(UserPointerFallback::Reservation)] = 1;
            expected.reservation[slot][static_cast<std::size_t>(row.cause)]                     = 1;
            UNSCOPED_INFO(std::format("reservation cause {}: only that cause counts, once", static_cast<int>(row.cause)));
            REQUIRE(FormatUserPointerConsumeCounts(run.up) == FormatUserPointerConsumeCounts(expected));
#endif
        }
    }
#if REREVVED_DEVELOPER
    const auto consumed = runDirtyReplay(NativeDrawHook::IndexedUp);
    for (const auto hook : { NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
    {
        const auto slot  = hook == NativeDrawHook::IndexedUp ? 0U : 1U;
        const auto exact = runDirtyReplay(hook, [](Memory& m)
                                          {
                                              store(m.data(), kGraphics + 0x2E38, 0);
                                              store(m.data(), kGraphics + 0x3194, 0);
                                              store(m.data(), kGraphics + 0x2954, 5);
                                          });
        UNSCOPED_INFO("a stride-dirty root alone counts the exact row");
        REQUIRE((exact.up.reservation[slot][static_cast<std::size_t>(Cause::FlushShaderDirty)] == 1 && exact.up.flushDirtyBits[slot][0x80000 >> 17] == 1 && exact.up.flushDirtyExact[slot] == 1));
        const auto mixed = runDirtyReplay(hook, [](Memory& m)
                                          {
                                              store(m.data(), kGraphics + 0x2E38, 0);
                                              store(m.data(), kGraphics + 0x3194, 0);
                                              store(m.data(), kGraphics + 0x2954, 5);
                                              store(m.data(), kGraphics + 0x4, 1);
                                          });
        UNSCOPED_INFO("another dirty qword leaves the bit subset but not the exact row");
        REQUIRE((mixed.up.flushDirtyBits[slot][0x80000 >> 17] == 1 && mixed.up.flushDirtyExact[slot] == 0));
    }
    using Guard = UserPointerDirtyGuard;

    // Out of the device span and below the ring, so the guards' alias checks pass. All-zero shaders make every
    // scalar an identity, and all-zero declaration masks make the fetch a hit.
    constexpr std::uint32_t kVs = 0x4C00, kPs = 0x5000, kDecl = 0x5400;
    const auto              reached = [](std::uint32_t bits)
    {
        return [=](Memory& m)
        {
            store(m.data(), kGraphics + 0x14, bits);
            store(m.data(), kGraphics + 0x2954, 4);
            store(m.data(), kGraphics + 0x3198, kVs);
            store(m.data(), kGraphics + 0x3194, kPs);
            store(m.data(), kGraphics + 0x2E2C, kDecl);
            store(m.data(), kGraphics + 0x30F0, 0x11223344);
            store(m.data(), kGraphics + 0x30F4, 0x55667788);
            store(m.data(), kGraphics + 0x30F8, 0x99AABBCC);
            store(m.data(), kGraphics + 0x30FC, 0xDDEEFF00);
            store(m.data(), kGraphics + 0x34CC, 0x5900);
            store(m.data(), 0x5900 + 152, 0x20000);
            store(m.data(), 0x5900 + 156, 0x20000);
        };
    };
    const auto runReached = [&](NativeDrawHook hook, std::uint32_t bits, const std::function<void(Memory&)>& adjust = {})
    {
        return runDirtyReplay(hook, [&](Memory& m)
                              {
                                  reached(bits)(m);
                                  if (adjust)
                                      adjust(m);
                              });
    };
    for (const auto hook : { NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
    {
        const auto slot = hook == NativeDrawHook::IndexedUp ? 0U : 1U;
        for (const auto bits : { 0x1A0000U, 0x1E0000U })
        {
            const auto run = runReached(hook, bits, [](Memory& m)
                                        {
                                            store(m.data(), kPs + 0x40, 0x100);
                                            store(m.data(), kPs + 0x28 + 0x100 + 8, 0x10000000);
                                            store(m.data(), kPs + 0x28 + 0x100 + 0xC, 1);
                                            store(m.data(), kPs + 0x28 + 0x100 + 0x18, 0xA);
                                            store(m.data(), kVs + 0x368 + 8, 4);
                                            store(m.data(), kVs + 0x368 + 0xC, 2);
                                            store(m.data(), kGraphics + 0x2A9C, 0x77);
                                        });
            using Store    = std::pair<std::uint32_t, std::uint32_t>;
            const std::array<Store, 8> replayed{ { { kGraphics + 0x2928, 0xA },
                                                   { kGraphics + 0x2E38, 0x04223344 },
                                                   { kGraphics + 0x2E3C, 0x55667788 },
                                                   { kGraphics + 0x2E40, 0x99AABBCC },
                                                   { kGraphics + 0x2E44, 0xDDEEFF00 },
                                                   { kGraphics + 0x2924, 3 },
                                                   { kGraphics + 0x2920, 0x10000004 },
                                                   { kVs + 0x40, 0x77 } } };
            UNSCOPED_INFO(std::format("0x{:x} consumes, replaying its shadows, stride and stamp before the dirty clears", bits));
            REQUIRE((run.consumed && run.up.consumedDirty == 1 && run.up.dirtyGuard == UserPointerConsumeCounts{}.dirtyGuard));
            REQUIRE((run.writes.size() == 20 && std::equal(replayed.begin(), replayed.end(), run.writes.begin()) && run.writes[8].first == kGraphics));
        }
        const auto noFetch = runReached(hook, 0x20000);
        UNSCOPED_INFO("the no-fetch row consumes with no cache replay");
        REQUIRE((noFetch.consumed && noFetch.up.consumedDirty == 1 && noFetch.writes.size() == 12 && noFetch.writes[0].first == kGraphics));
        const auto stride = runReached(hook, 0x120000, [](Memory& m)
                                       {
                                           store(m.data(), kGraphics + 0x2E38, 0);
                                       });
        UNSCOPED_INFO("the entry stride's own 0x80000 selects the fetch row");
        REQUIRE((stride.consumed && stride.writes.size() == 20 && stride.writes[1].second == 0x04223344));
        for (const auto& [bits, words] : { std::pair{ 0x1A0000U, 12U }, std::pair{ 0x20000U, 2U } })
        {
            const auto limit = [](std::uint32_t bytes)
            {
                return [=](Memory& m)
                {
                    store(m.data(), kGraphics + 0x38, 0x6000 + bytes);
                };
            };
            UNSCOPED_INFO(std::format("0x{:x} is bounded at {} words", bits, words));
            REQUIRE(runReached(hook, bits, limit(4 * words)).consumed);
            const auto over = runReached(hook, bits, limit(4 * words - 1));
            UNSCOPED_INFO(std::format("0x{:x} one byte short refuses as soft_limit", bits));
            REQUIRE((!over.consumed && over.writes.empty() && over.up.reservation[slot][static_cast<std::size_t>(Cause::SoftLimit)] == 1 && over.up.flushDirtyBits[slot][bits >> 17] == 1));
        }
    }

    struct GuardRow
    {
        const char*                  what;
        std::uint32_t                bits;
        std::function<void(Memory&)> memory;
        Guard                        guard;
    };

    const auto word = [](std::uint32_t address, std::uint32_t value)
    {
        return [=](Memory& m)
        {
            store(m.data(), address, value);
        };
    };
    const std::vector<GuardRow> guards{
        { "a row with PS work but no fetch has no contract", 0x120000, {}, Guard::Row },
        { "the exact 0x80000 row carries no 0x20000", 0x80000, {}, Guard::Row },
        { "no PS leaves the contract", 0x1A0000, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x3194, 0);
              store(m.data(), kGraphics + 0x2954, 5);
          },
          Guard::Row },
        { "the Z tail is not ordinary", 0x1A0000, word(kGraphics + 0x2ABC, 0x40000000), Guard::Ordinary },
        { "a no-patch mode is inline", 0x1A0000, word(kGraphics + 0x2ABC, 0x80000000), Guard::Primary },
        { "no declaration is no primary hit", 0x1A0000, word(kGraphics + 0x2E2C, 0), Guard::Primary },
        { "VS flag 0x40 is no primary hit", 0x1A0000, word(kVs + 872, 0x40), Guard::Primary },
        { "PS metadata in the device span", 0x20000, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x3194, 0x400);
              store(m.data(), 0x440, 0x1000);
          },
          Guard::Extent },
        { "VS metadata in the ring", 0x1A0000, word(kVs + 0x380, 0x1100), Guard::Extent },
        { "the no-fetch row still loads VS metadata", 0x20000, word(kVs + 0x380, 0x1100), Guard::Extent },
        { "pool fields in the ring", 0x1A0000, word(kGraphics + 0x34CC, 0x6000 - 152), Guard::Extent },
        { "the null-pool progress word in the ring", 0x1A0000, [&](Memory& m)
          {
              placeNullPool(m);
              store(m.data(), kGraphics + 0x2A90, 0x6000 - 4);
          },
          Guard::Extent },
        { "a misaligned PS metadata", 0x20000, word(kPs + 0x40, 1), Guard::Extent },
        { "a PS import flag with no G+0x34C0", 0x20000, word(kPs + 0x28, 0x10), Guard::Import },
        { "a VS import flag with no G+0x34C0", 0x20000, word(kVs + 872, 0x10), Guard::Import },
        { "AC6C8 would emit", 0x20000, [](Memory& m)
          {
              store(m.data(), kGraphics + 0x2E4C, 1U << 20);
              store(m.data(), kGraphics + 0x2940, 2);
              store(m.data(), kGraphics + 0x2ABC, 0x00040000);
          },
          Guard::HizEmit },
        { "AC6C8 would set the pending byte", 0x20000, word(kGraphics + 0x2934, 0x76), Guard::HizPending },
        { "the PS word would set sticky bit 8", 0x20000, word(kPs + 0x28 + 8, 0x20000000), Guard::Sticky },
        { "the stamp store would reach the pool fields", 0x1A0000, word(kGraphics + 0x34CC, kVs + 0x40 - 152), Guard::Extent },
        { "the returned 0x100 selects AC8C8", 0x20000, word(kGraphics + 0x2C, 0x100), Guard::FreshMask },
        { "the returned 0x8000 selects AC8C8", 0x1A0000, word(kGraphics + 0x2C, 0x8000), Guard::FreshMask },
    };
    for (const auto& row : guards)
    {
        for (const auto hook : { NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
        {
            const auto slot = hook == NativeDrawHook::IndexedUp ? 0U : 1U;
            const auto run  = runReached(hook, row.bits, row.memory);
            UNSCOPED_INFO(row.what);
            REQUIRE((!run.consumed && run.writes.empty() && run.after == run.before));
            UNSCOPED_INFO(row.what);
            REQUIRE((run.up.reservation[slot][static_cast<std::size_t>(Cause::FlushShaderDirty)] == 1 && run.up.dirtyGuard[slot][static_cast<std::size_t>(row.guard)] == 1));
        }
    }
    {
        const auto runHiz = [&](std::uint32_t bits, const std::function<void(Memory&)>& adjust)
        {
            return runReached(NativeDrawHook::IndexedUp, bits, [&](Memory& m)
                              {
                                  adjust(m);
                              });
        };
        const auto bit0 = [](Memory& m)
        {
            store(m.data(), kGraphics + 0x2ABC, 0x2000);
            store(m.data(), kGraphics + 0x2934, 2);
        };
        using Store         = std::pair<std::uint32_t, std::uint32_t>;
        const auto noFetch0 = runHiz(0x20000, bit0);
        UNSCOPED_INFO("a no-fetch row stores the new G+0x2940 first");
        REQUIRE((noFetch0.consumed && noFetch0.up.consumedDirty == 1 && noFetch0.writes.front() == Store{ kGraphics + 0x2940, 1 }));
        const auto noFetch1 = runHiz(0x20000, word(kGraphics + 0x2E4C, 1U << 20));
        UNSCOPED_INFO("bit 1 replays the same way");
        REQUIRE((noFetch1.consumed && noFetch1.writes.front() == Store{ kGraphics + 0x2940, 2 }));
        const auto fetch = runHiz(0x1A0000, bit0);
        UNSCOPED_INFO("a fetch row stores G+0x2940 before its shadows");
        REQUIRE((fetch.consumed && fetch.writes.size() > 1 && fetch.writes[0] == Store{ kGraphics + 0x2940, 1 } && fetch.writes[1].first == kGraphics + 0x2928));
        const auto same = runHiz(0x20000, [](Memory&)
                                 {
                                 });
        UNSCOPED_INFO("an unchanged word stores nothing extra");
        REQUIRE((same.consumed && std::none_of(same.writes.begin(), same.writes.end(), [](const Store& s)
                                               {
                                                   return s.first == kGraphics + 0x2940;
                                               })));
        const auto emits = runHiz(0x20000, [](Memory& m)
                                  {
                                      store(m.data(), kGraphics + 0x2E4C, 1U << 20);
                                      store(m.data(), kGraphics + 0x2ABC, 0x00040000);
                                  });
        UNSCOPED_INFO("a changed word that would also emit stays refused");
        REQUIRE((!emits.consumed && emits.writes.empty() && emits.up.dirtyGuard[0][static_cast<std::size_t>(Guard::HizEmit)] == 1));
        const auto pending = runHiz(0x20000, word(kGraphics + 0x2934, 0x76));
        UNSCOPED_INFO("the pending byte stays refused");
        REQUIRE((!pending.consumed && pending.writes.empty() && pending.up.dirtyGuard[0][static_cast<std::size_t>(Guard::HizPending)] == 1));
        dirtyUnwritable       = kGraphics + 0x2940;
        const auto unwritable = runHiz(0x20000, bit0);
        dirtyUnwritable.reset();
        UNSCOPED_INFO("an unwritable G+0x2940 refuses before any store");
        REQUIRE((!unwritable.consumed && unwritable.writes.empty() && unwritable.up.dirtyGuard[0][static_cast<std::size_t>(Guard::Extent)] == 1));
        const auto later = runHiz(0x20000, [&](Memory& m)
                                  {
                                      bit0(m);
                                      store(m.data(), kGraphics + 0x2C, 0x100);
                                  });
        UNSCOPED_INFO("a later guard's refusal stores nothing");
        REQUIRE((!later.consumed && later.writes.empty() && later.up.dirtyGuard[0][static_cast<std::size_t>(Guard::FreshMask)] == 1));
    }
    {
        constexpr std::uint32_t kPsList = kPs + 0x28 + 0x100, kVsList = kVs + 0x368 + 0x100;
        // Two PS tuples before a zero count, and one VS tuple.
        const auto listed = [&](std::uint32_t limitBytes)
        {
            return [=](Memory& m)
            {
                store(m.data(), kPs + 0x3C, 0x100);
                store(m.data(), kVs + 0x37C, 0x100);
                store(m.data(), kPsList + 0x10, 32);
                store(m.data(), kPsList + 0x14, 0x00100002);
                store(m.data(), kPsList + 0x18, 0x40);
                store(m.data(), kPsList + 0x1C, 0x00200001);
                store(m.data(), kPsList + 0x20, 0x80);
                store(m.data(), kPsList + 0x2C, 0x00300001);
                store(m.data(), kVsList + 0x10, 8);
                store(m.data(), kVsList + 0x14, 0x00300001);
                store(m.data(), kVsList + 0x18, 0xC0);
                store(m.data(), kGraphics + 0x38, 0x6000 + limitBytes);
            };
        };
        for (const auto hook : { NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
        {
            const auto plain = runReached(hook, 0x1A0000);
            const auto fits  = runReached(hook, 0x1A0000, listed(4 * (12 + 12)));
            UNSCOPED_INFO("listed records consume with the same stores as no records");
            REQUIRE((fits.consumed && fits.up.consumedDirty == 1 && fits.writes == plain.writes));
        }
        const auto over = runReached(NativeDrawHook::NonindexedUp, 0x1A0000, listed(4 * (12 + 12) - 1));
        UNSCOPED_INFO("three tuples before the zero count add twelve words to the bound");
        REQUIRE((!over.consumed && over.writes.empty() && over.up.reservation[1][static_cast<std::size_t>(Cause::SoftLimit)] == 1));
        const auto refused = [&](const char* what, const std::function<void(Memory&)>& adjust)
        {
            const auto run = runReached(NativeDrawHook::NonindexedUp, 0x1A0000, [&](Memory& m)
                                        {
                                            listed(4 * (12 + 12))(m);
                                            if (adjust)
                                                adjust(m);
                                        });
            UNSCOPED_INFO(what);
            REQUIRE((!run.consumed && run.writes.empty() && run.up.dirtyGuard[1][static_cast<std::size_t>(Guard::Extent)] == 1));
        };
        const auto lengthEnds = [&](std::uint32_t length)
        {
            return runReached(NativeDrawHook::NonindexedUp, 0x1A0000, [&](Memory& m)
                              {
                                  listed(4 * (12 + 12))(m);
                                  store(m.data(), kPsList + 0x10, length);
                                  store(m.data(), kPsList + 0x24, 0x00400001);
                              });
        };
        UNSCOPED_INFO("the length ends the walk before a later nonzero tuple");
        REQUIRE(lengthEnds(16).consumed);
        const auto rounded = lengthEnds(17);
        UNSCOPED_INFO("a partial trailing tuple still counts");
        REQUIRE((!rounded.consumed && rounded.up.reservation[1][static_cast<std::size_t>(Cause::SoftLimit)] == 1));
        refused("a length that wraps the guest cursor refuses", [](Memory& m)
                {
                    store(m.data(), kPsList + 0x10, 0xFFFFFFF0);
                });
        for (const auto address : { kPsList + 0x1C, kPsList + 0x20, kVsList + 0x18, std::uint32_t{ kPs + 0x18 }, std::uint32_t{ kVs + 0x20 } })
        {
            dirtyUnreadable = address;
            refused(std::format("an unreadable word at 0x{:x} refuses", address).c_str(), {});
            dirtyUnreadable.reset();
        }
    }
    UNSCOPED_INFO("a nonzero list offset with no first count holds no record");
    REQUIRE(runReached(NativeDrawHook::IndexedUp, 0x1A0000, [](Memory& m)
                       {
                           store(m.data(), kPs + 0x3C, 0x100);
                           store(m.data(), kVs + 0x37C, 0x100);
                           store(m.data(), kPs + 0x28 + 0x100 + 0x10, 16);
                           store(m.data(), kVs + 0x368 + 0x100 + 0x10, 16);
                       })
                .consumed);
    UNSCOPED_INFO("a known sticky bit holds");
    REQUIRE(runReached(NativeDrawHook::IndexedUp, 0x1A0000, [](Memory& m)
                       {
                           store(m.data(), kPs + 0x28 + 8, 0x20000000);
                           store(m.data(), kGraphics + 0x2ABC, 0x0800);
                       })
                .consumed);
    {
        const auto miss = runDirtyReplay(NativeDrawHook::IndexedUp, [&](Memory& m)
                                         {
                                             REXCVAR_SET(native_consume_dirty_vertex_fetch, true);
                                             reached(0x1A0000)(m);
                                             store(m.data(), kDecl + 48, 1);
                                         });
        UNSCOPED_INFO("a fetch miss the vertex fetch cvar admitted is no primary hit");
        REQUIRE((!miss.consumed && miss.up.dirtyGuard[0][static_cast<std::size_t>(Guard::Primary)] == 1));
    }
    {
        const auto fetchRoute = [](const UserPointerConsumeCounts& counts, FetchRoute route)
        {
            return counts.fetchRoute[0][static_cast<std::size_t>(route)];
        };
        const auto miss = runReached(NativeDrawHook::IndexedUp, 0x1A0000, [](Memory& m)
                                     {
                                         store(m.data(), kDecl + 48, 1);
                                     });
        UNSCOPED_INFO("a dirty vertex fetch refusal names the arm its root takes");
        REQUIRE((miss.up.fallback[0][static_cast<std::size_t>(UserPointerFallback::DirtyVertexFetch)] == 1 && fetchRoute(miss.up, FetchRoute::Reusable) == 1));
        UNSCOPED_INFO("a consumed fetch row counts no arm");
        REQUIRE(runReached(NativeDrawHook::IndexedUp, 0x1A0000).up.fetchRoute == UserPointerConsumeCounts{}.fetchRoute);
    }
    {
        // The VS metadata apart from the list header at VS+0x368.
        constexpr std::uint32_t kMv        = kVs + 0x40 + 0x368;
        const auto              runLinkage = [&](std::uint32_t bits, const std::function<void(Memory&)>& adjust)
        {
            return runReached(NativeDrawHook::IndexedUp, bits, [&](Memory& m)
                              {
                                  adjust(m);
                              });
        };
        const auto differing = [](Memory& m)
        {
            store(m.data(), kVs + 0x380, 0x40);
            store(m.data(), kPs + 0x40, 0x100);
            store(m.data(), kPs + 0x28 + 0x100 + 8, 0x10000000);
            store(m.data(), kPs + 0x28 + 0x100 + 0xC, 1);
            store(m.data(), kPs + 0x28 + 0x100 + 0x14, 3);
            store(m.data(), kPs + 0x28 + 0x100 + 0x18, 0xA);
            store(m.data(), kMv + 8, 0x00F00004);
            store(m.data(), kMv + 0xC, 2);
            store(m.data(), kGraphics + 0x2A9C, 0x77);
        };
        using Store         = std::pair<std::uint32_t, std::uint32_t>;
        const auto expected = [](std::uint32_t modes, std::uint32_t shadow20)
        {
            return std::array<Store, 8>{ { { kGraphics + 0x2928, 0xA },
                                           { kGraphics + 0x2ABC, modes },
                                           { kGraphics + 0x2E40, 0x99AABBCC },
                                           { kGraphics + 0x2E44, 0xDDEEFF00 },
                                           { kGraphics + 0x2E38, 0x04223344 },
                                           { kGraphics + 0x2E3C, 0x55667788 },
                                           { kGraphics + 0x2924, 3 },
                                           { kGraphics + 0x2920, shadow20 } } };
        };
        const auto replays = [&](const auto& run, const std::array<Store, 8>& stores)
        {
            return run.consumed && run.up.consumedDirty == 1 && run.up.consumedDirtyVertexFetch == 0 && run.up.dirtyGuard == UserPointerConsumeCounts{}.dirtyGuard &&
                   run.writes.size() == 20 && std::equal(stores.begin(), stores.end(), run.writes.begin()) && run.writes[8].first == kGraphics;
        };
        // PS linkage 3 gives program field 2, replacing the VS's 0xF, and sets byte G+0x2ABE bit 0x80.
        for (const auto bits : { 0x1A0000U, 0x1E0000U, 0x120000U })
        {
            UNSCOPED_INFO(std::format("0x{:x} with differing linkage replays the inline copy's CPU stores", bits));
            REQUIRE(replays(runLinkage(bits, differing), expected(0x00008000, 0x10200004)));
        }
        UNSCOPED_INFO("a primary key miss does not refuse an inline copy");
        REQUIRE(replays(runLinkage(0x1A0000, [&](Memory& m)
                                   {
                                       differing(m);
                                       store(m.data(), kDecl + 48, 1);
                                   }),
                        expected(0x00008000, 0x10200004)));
        const std::array<std::pair<const char*, std::function<void(Memory&)>>, 3> earlyExits{ {
            { "a VS program kind 7", [](Memory& m)
              {
                  store(m.data(), kMv + 8, 0x07F00004);
              } },
            { "VS linkage bit 0x40000", [](Memory& m)
              {
                  store(m.data(), kMv + 0x14, 0x40000);
              } },
            { "PS linkage bit 0x20000", [](Memory& m)
              {
                  store(m.data(), kPs + 0x28 + 0x100 + 0x14, 0x20003);
              } },
        } };
        for (const auto& [name, exit] : earlyExits)
        {
            const auto    run = runLinkage(0x1A0000, [&](Memory& m)
                                           {
                                            differing(m);
                                            exit(m);
                                           });
            std::uint32_t vs8 = 0x00F00004;
            if (std::string_view{ name }.starts_with("a VS"))
                vs8 = 0x07F00004;
            UNSCOPED_INFO(std::format("{} leaves the program field", name));
            REQUIRE(replays(run, expected(0x00008000, vs8 | 0x10000000)));
        }
        const auto sticky = [&](Memory& m)
        {
            differing(m);
            store(m.data(), kPs + 0x28 + 0x100 + 0x14, 0);
            store(m.data(), kGraphics + 0x2ABC, 0x00008000);
        };
        UNSCOPED_INFO("a set byte G+0x2ABE bit 0x80 with equal linkage copies inline, clears it and keeps the program field");
        REQUIRE(replays(runLinkage(0x1A0000, sticky), expected(0, 0x10F00004)));
        UNSCOPED_INFO("row 0x120000 reaches the same copy through the set bit");
        REQUIRE(replays(runLinkage(0x120000, sticky), expected(0, 0x10F00004)));
        const auto plainRow = runLinkage(0x120000, [](Memory&)
                                         {
                                         });
        UNSCOPED_INFO("row 0x120000 with no inline copy stays refused");
        REQUIRE((!plainRow.consumed && plainRow.up.dirtyGuard[0][static_cast<std::size_t>(Guard::Row)] == 1));
        const auto patch = runLinkage(0x1A0000, [](Memory& m)
                                      {
                                          store(m.data(), kDecl + 48, 1);
                                      });
        UNSCOPED_INFO("a key miss with equal linkage still refuses");
        REQUIRE((!patch.consumed && patch.up.fallback[0][static_cast<std::size_t>(UserPointerFallback::DirtyVertexFetch)] == 1));
        const auto oversized = runLinkage(0x1A0000, [&](Memory& m)
                                          {
                                              differing(m);
                                              store(m.data(), kMv + 4, 0x100000);
                                              store(m.data(), kGraphics + 0x38, 0x7000);
                                          });
        UNSCOPED_INFO("the copy's request counts against the ring limits");
        REQUIRE((!oversized.consumed && oversized.writes.empty() && oversized.up.reservation[0][static_cast<std::size_t>(Cause::SoftLimit)] == 1));
        const auto wrapping = runLinkage(0x1A0000, [&](Memory& m)
                                         {
                                             differing(m);
                                             store(m.data(), kMv + 4, 0xFFFFFFEC);
                                         });
        UNSCOPED_INFO("a code length whose request wraps refuses");
        REQUIRE((!wrapping.consumed && wrapping.up.dirtyGuard[0][static_cast<std::size_t>(Guard::Extent)] == 1));
        const auto noDecl = runLinkage(0x1A0000, [&](Memory& m)
                                       {
                                           differing(m);
                                           store(m.data(), kGraphics + 0x2E2C, 0);
                                       });
        UNSCOPED_INFO("an inline copy with no declaration stays refused");
        REQUIRE((!noDecl.consumed && noDecl.up.dirtyGuard[0][static_cast<std::size_t>(Guard::Primary)] == 1));
        dirtyUnwritable       = kGraphics + 0x2ABC;
        const auto unwritable = runLinkage(0x1A0000, differing);
        dirtyUnwritable.reset();
        UNSCOPED_INFO("an unwritable flag word refuses before any store");
        REQUIRE((!unwritable.consumed && unwritable.writes.empty() && unwritable.up.dirtyGuard[0][static_cast<std::size_t>(Guard::Extent)] == 1));
    }
    for (const auto address : { kGraphics + 0x2920, kGraphics + 0x2928, kGraphics + 0x2E44, kVs + 0x40 })
    {
        dirtyUnwritable       = address;
        const auto unwritable = runReached(NativeDrawHook::IndexedUp, 0x1A0000);
        dirtyUnwritable.reset();
        UNSCOPED_INFO("an unwritable replay destination refuses before any store");
        REQUIRE((!unwritable.consumed && unwritable.writes.empty() && unwritable.up.dirtyGuard[0][static_cast<std::size_t>(Guard::Extent)] == 1));
    }
    const auto wrapped = [](Memory& m)
    {
        placeNullPool(m);
        store(m.data(), kGraphics + 0x3A44, 0x67F0);
        store(m.data(), kGraphics + 0x3A4C, 0x100);
        store(m.data(), kGraphics + 0x3A50, 0x1000);
        store(m.data(), 0x5804, 1);
    };
    UNSCOPED_INFO("an allocator wrap consumes on a bounded root");
    REQUIRE(runDirtyReplay(NativeDrawHook::NonindexedUp, wrapped).consumed);
    const auto wrapOn = runReached(NativeDrawHook::NonindexedUp, 0x1A0000, [&](Memory& m)
                                   {
                                       wrapped(m);
                                   });
    UNSCOPED_INFO("an admitted shader-dirty root consumes a wrap with the ordinary replay and no pool store");
    REQUIRE((wrapOn.consumed && wrapOn.up.consumedDirty == 1 && wrapOn.up.reservation == UserPointerConsumeCounts{}.reservation && wrapOn.writes.size() > 1 && wrapOn.writes.front().first == kGraphics + 0x2928 &&
             std::none_of(wrapOn.writes.begin(), wrapOn.writes.end(), [](const auto& s)
                          {
                              return s.first >= kGraphics + 0x3A3C && s.first < kGraphics + 0x3A5C;
                          })));
    UNSCOPED_INFO("a consumed wrapper counts no reservation cause");
    REQUIRE((consumed.consumed && consumed.up.reservation == UserPointerConsumeCounts{}.reservation));
    dirtyUnreadable       = kGraphics + 0x34;
    const auto unreadable = runDirtyReplay(NativeDrawHook::IndexedUp);
    dirtyUnreadable.reset();
    UNSCOPED_INFO("an Unreadable refusal counts no reservation cause");
    REQUIRE((unreadable.up.fallback[0][static_cast<std::size_t>(UserPointerFallback::Unreadable)] == 1 && unreadable.up.reservation == UserPointerConsumeCounts{}.reservation));
    UNSCOPED_INFO("each run's take reset the reservation causes");
    REQUIRE(TakeUserPointerConsumeCounts().reservation == UserPointerConsumeCounts{}.reservation);
    UserPointerConsumeCounts format;
    format.reservation[0][static_cast<std::size_t>(Cause::SoftLimit)]       = 3;
    format.reservation[0][static_cast<std::size_t>(Cause::IndexNullModel)]  = 4;
    format.reservation[1][static_cast<std::size_t>(Cause::VertexThreshold)] = 5;
    format.flushDirtyBits[1][0x80000 >> 17]                                 = 6;
    format.flushDirtyExact[1]                                               = 7;
    format.dirtyGuard[1][static_cast<std::size_t>(Guard::FreshMask)]        = 8;
    format.fetchRoute[1][static_cast<std::size_t>(FetchRoute::Busy)]        = 9;
    UNSCOPED_INFO("the causes format per wrapper and only when counted");
    REQUIRE(FormatUserPointerConsumeCounts(format) ==
            " draw_consumed_indexed_up=0 draw_consumed_nonindexed_up=0 draw_consumed_user_pointer_tiled=0 draw_consumed_user_pointer_dirty=0 draw_consumed_user_pointer_dirty_vertex_fetch=0"
            " draw_reservation_indexed_up_soft_limit=3 draw_reservation_indexed_up_index_null_model=4 draw_reservation_nonindexed_up_vertex_threshold=5"
            " draw_flush_dirty_nonindexed_up_80000=6 draw_flush_dirty_nonindexed_up_exact_80000=7"
            " draw_dirty_guard_nonindexed_up_fresh_mask=8"
            " draw_fetch_route_nonindexed_up_busy=9");
#endif
}

// Bounded instruction replay of the retained ACC60 fast/AC610 retry and C400
// descriptor arms (.117.cpp:12779..12805, .88.cpp:AC6B0, .85.cpp:13024..13039).
// Generated Originals are not linked into this fixture.
void retainedDirtyReaders(std::vector<std::uint8_t>& memory, bool tight, bool grow, unsigned& retries, unsigned& growth)
{
    auto* base   = memory.data();
    auto  cursor = load(base, kGraphics + 0x30);
    store(base, kGraphics + 0x34, cursor + (tight ? 4 : 12));
    const auto emit = [&](std::uint32_t offset, std::uint64_t mask, std::uint32_t header, std::uint32_t shadow)
    {
        const auto bits = (std::uint64_t{ load(base, kGraphics + offset) } << 32) | load(base, kGraphics + offset + 4);
        if (!(bits & mask))
            return;
        if (cursor + 4 >= load(base, kGraphics + 0x34))
        {
            ++retries;
            cursor = 0x6100;
        }
        store(base, cursor + 4, header);
        store(base, cursor + 8, load(base, kGraphics + shadow));
        cursor += 8;
    };
    emit(16, 0x800, 0x2200, 0x2934);
    emit(24, 0x0040000000000000ULL, 0x2280, 0x2964);
    emit(32, 0x2000000000ULL, 0x2300, 0x29B8);
    store(base, kGraphics + 0x30, cursor);
    const auto segment = load(base, kGraphics + 0x3A50);
    auto       list    = load(base, kGraphics + 0x3440);
    store(base, kGraphics + 0x3444, list + (grow ? 0 : 8));
    if (std::uint64_t{ list } + 8 > load(base, kGraphics + 0x3444))
    {
        ++growth;
        list = 0x6500;
    }
    const auto translated = (segment & 0x1FFFFFFF) + ((((segment << 12 | segment >> 20) & 0xFFF) + 0x200) & 0x1000);
    store(base, list, 0x81000000 | ((cursor + 4 - segment) >> 2));
    store(base, list + 4, translated);
    store(base, kGraphics + 0x3440, list + 8);
}

void testDrawDirtyRetainedReaders()
{
    for (const auto hook : { NativeDrawHook::IndexedBuffer, NativeDrawHook::IndexedUp, NativeDrawHook::NonindexedUp })
    {
        for (const auto witness : { 16U, 24U, 32U })
        {
            for (const bool tight : { false, true })
            {
                for (const bool grow : { false, true })
                {
                    const auto run = runDirtyReplay(hook, [=](std::vector<std::uint8_t>& memory)
                                                    {
                                                        store(memory.data(), kGraphics + witness, witness == 24 ? 0x00400000 : witness == 32 ? 0x20
                                                                                                                                             : 0);
                                                        store(memory.data(), kGraphics + witness + 4, witness == 16 ? 0x800 : 0);
                                                        store(memory.data(), kGraphics + 0x3A50, 0x5F00);
                                                        store(memory.data(), kGraphics + 0x3440, 0x6400);
                                                    });
                    UNSCOPED_INFO("retained reader witness is consumed");
                    REQUIRE(run.consumed);
                    auto     actual = run.after, expected = dirtyExit(run.before, hook != NativeDrawHook::IndexedBuffer), sticky = run.before;
                    unsigned retry = 0, growth = 0, expectedRetry = 0, expectedGrowth = 0, stickyRetry = 0, stickyGrowth = 0;
                    retainedDirtyReaders(actual, tight, grow, retry, growth);
                    retainedDirtyReaders(expected, tight, grow, expectedRetry, expectedGrowth);
                    retainedDirtyReaders(sticky, tight, grow, stickyRetry, stickyGrowth);
                    UNSCOPED_INFO("retained ACC60/C400 sees Original's cursor and record length after replay");
                    REQUIRE((actual == expected && retry == 0 && growth == static_cast<unsigned>(grow)));
                    UNSCOPED_INFO("the exact C400 record length stays 65 dwords");
                    REQUIRE((load(actual.data(), kGraphics + 0x30) == 0x6000 && load(actual.data(), (grow ? 0x6500 : 0x6400)) == 0x81000041));
                    UNSCOPED_INFO("the sticky counterfactual exercises the extra ACC60 write or insufficient-space retry");
                    REQUIRE((load(sticky.data(), kGraphics + 0x30) != 0x6000 && stickyRetry == static_cast<unsigned>(tight)));
                }
            }
        }
    }
}

void testDrawDirtyLaterOriginal()
{
    const auto run = runDirtyReplay(NativeDrawHook::IndexedBuffer, [](std::vector<std::uint8_t>& memory)
                                    {
                                        store(memory.data(), kGraphics + 0x14, 0x80000);
                                        store(memory.data(), kGraphics + 0x2C, 0x80000);
                                        store(memory.data(), kGraphics + 0x38, 0x5FFC);
                                    });
    UNSCOPED_INFO("IndexedBuffer consumes the bit80000 retained-reader witness");
    REQUIRE(run.consumed);
    // AE558..AE5B4 compatible-hit publication; AC8F0 tests overflow before
    // special dirty bits. A later independent setter must still activate both.
    const auto original = [](std::vector<std::uint8_t>& memory, unsigned& flushes)
    {
        auto*      base   = memory.data();
        const auto dirty  = load(base, kGraphics + 0x14);
        auto       cursor = load(base, kGraphics + 0x30);
        if ((dirty & load(base, kGraphics + 0x2C)) && cursor > load(base, kGraphics + 0x38))
            ++flushes;
        if (dirty & 0x80000)
        {
            store(base, cursor + 4, 0xC0012700);
            store(base, cursor + 8, 0x20001000);
            store(base, cursor + 12, 4);
            store(base, 0x2000 + 40 + 24, 7);
            store(base, kGraphics + 0x30, cursor + 12);
        }
    };
    auto     cleared = run.after, sticky = run.before;
    unsigned clearedFlush = 0, stickyFlush = 0;
    original(cleared, clearedFlush);
    original(sticky, stickyFlush);
    UNSCOPED_INFO("cleared dirty state skips later compatible-hit emission, stamp and G28 overflow");
    REQUIRE((cleared == run.after && clearedFlush == 0));
    UNSCOPED_INFO("a later Original with bit80000 emits 12 bytes, stamps the selected record and enters the guarded overflow");
    REQUIRE((load(sticky.data(), kGraphics + 0x30) == 0x600C && load(sticky.data(), 0x2040) == 7 && stickyFlush == 1));
    store(cleared.data(), kGraphics + 0x14, 0x80000);
    original(cleared, clearedFlush);
    UNSCOPED_INFO("an independent dirty setter still reaches the Original compatible-hit and overflow arms");
    REQUIRE((cleared == sticky && clearedFlush == 1));
}

std::vector<std::uint8_t> hexBytes(const char* text)
{
    std::vector<std::uint8_t> bytes;
    const auto                digit = [](char c)
    {
        return static_cast<std::uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    for (; text[0] && text[1]; text += 2)
        bytes.push_back(static_cast<std::uint8_t>(digit(text[0]) << 4 | digit(text[1])));
    return bytes;
}

// Inputs of the vertex fetch patch 0x826AD150 and the microcode image its recompiled instructions leave
// (rerevved_recomp.3.cpp:12695-13533), from the bytes 0x40 + 7 * i. They are the guest-instruction oracle cases of
// vertex_fetch_replay_test.cpp: the patch is not derived from the code under test here.
struct FetchMissCase
{
    std::uint32_t codeSlots;
    const char *  records, *templates, *declaration, *strides, *swizzle, *format, *expected;
};

const FetchMissCase kFetchMissCases[] = {
    { 5, "160050032ba02002", "73da58e654448babfde30c43ac18046e9fa67a84f8f6c203", "", "01000603060106090907040507090701", "e0001c00038000700008000a0008000e", "03000403000102050301040105020103020401030100030405020400020002030205010403010400050204010205000103000204000205000201030200030101", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae185f8046e9f864b248000000145fa58e614468b2d8000000190979ea5acb3bac1c8cfd6dd" },
    { 6, "2e2030043350200214905003", "95046af32d522a59fea1f08bb641fea5ed1cb8f4c14d246dcd927c5007c16a901c3dba4a", "000000045b0ecd716905002700020000cb366d319e0300180000000092a068639401004f", "08080603070907070907070604050907", "6d31f2f55d5d028f2b39997764c2fa24", "02010002010202000204010103030001050002050205020400030201020501010001010001010300000101030502030503010202050400010005050105040205", "40474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae181f46af32d711fff80000006c5f27c5007f15fb20000010885f1fea5ad068bed80000008e4ebf2f900070e151c232a31" },
};

void testConsumeIndexedBuffer()
{
    constexpr std::uint32_t    kCaller = 0x8250C768, kEdge = 0x7F00;
    std::atomic<std::uint64_t> began{ 0 }, recorded{ 0 };
    auto                       config = skipConfig();
    config.read                       = +[](const std::uint8_t* base, std::uint32_t address, std::uint32_t& value)
    {
        return (!dirtyUnreadable || address != *dirtyUnreadable) && readFixture(base, address, value);
    };
    config.write    = writeFixture;
    config.writable = writableFixture;
    config.began    = [&](const NativeDrawSubmission&)
    {
        ++began;
    };
    config.recorded = [&](const NativeDrawSubmission&, std::optional<NativeDrawReason>)
    {
        ++recorded;
    };
    ScopedDispatcher dispatcher(std::move(config));

    struct Run
    {
        std::uint64_t             originals = 0, began = 0, recorded = 0, replayWrites = 0;
        PPCContext                ctx{};
        std::vector<std::uint8_t> before, after;
    };

    // One IndexedBuffer root with the dispatcher installed or not.
    const auto draw = [&](auto&& prepare, bool observed = true, std::uint32_t graphics = kGraphics, std::uint32_t r1 = kStack, std::uint32_t indexCount = 0)
    {
        Run run;
        run.after = guestMemory();
        placeStack(run.after.data(), r1);
        prepare(run.after);
        run.before     = run.after;
        run.ctx        = entry(kCaller);
        run.ctx.r1.u64 = r1;
        run.ctx.r3.u64 = graphics;
        if (indexCount)
            run.ctx.r7.u64 = indexCount;
        const auto originals = bufferOriginals.load(), seenBegan = began.load(), seenRecorded = recorded.load(), seenWrites = fixtureWrites.load();
        if (observed)
            install(dispatcher);
        sub_826A39F8(run.ctx, run.after.data());
        if (observed)
            remove();
        run.originals    = bufferOriginals - originals;
        run.began        = began - seenBegan;
        run.recorded     = recorded - seenRecorded;
        run.replayWrites = fixtureWrites - seenWrites;
        return run;
    };
    const auto none = [](std::vector<std::uint8_t>&)
    {
    };
    // Original ran once, nothing was consumed, and `reason` is the only fallback counted.
    const auto requireFallback = [](const Run& run, IndexedBufferFallback reason, const char* message)
    {
#if REREVVED_DEVELOPER
        const auto    counts = TakeIndexedBufferConsumeCounts();
        std::uint64_t others = 0;
        for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
            if (i != static_cast<std::size_t>(reason))
                others += counts.fallback[i];
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 1 && run.replayWrites == 0 && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(counts.fallback[static_cast<std::size_t>(reason)] == 1) && DEV_CHECK(others == 0)));
    };
    // Original was skipped and the root counted once, in the given subsets.
    const auto requireConsumed = [](const Run& run, bool tiled, bool dirty, const char* message, int prepass = -1)
    {
#if REREVVED_DEVELOPER
        const auto    counts = TakeIndexedBufferConsumeCounts();
        std::uint64_t fell   = 0;
        for (const auto count : counts.fallback)
            fell += count;
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(counts.consumedTiled == (tiled ? 1U : 0U)) && DEV_CHECK(counts.consumedDirty == (dirty ? 1U : 0U)) && DEV_CHECK(counts.consumedDirtyVertexFetch == 0) && DEV_CHECK(fell == 0) && DEV_CHECK(prepass < 0 || counts.consumedTiledPrepass == static_cast<std::uint64_t>(prepass))));
    };
    // Original was skipped for a dirty root the dirty vertex fetch cvar admitted: counted once as dirty and as dirty vertex fetch.
    const auto requireConsumedFetch = [](const Run& run, const char* message)
    {
#if REREVVED_DEVELOPER
        const auto    counts = TakeIndexedBufferConsumeCounts();
        std::uint64_t fell   = 0;
        for (const auto count : counts.fallback)
            fell += count;
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(counts.consumedTiled == 0) && DEV_CHECK(counts.consumedDirty == 1) && DEV_CHECK(counts.consumedDirtyVertexFetch == 1) && DEV_CHECK(fell == 0)));
        UNSCOPED_INFO("a root admitted with a pending vertex fetch patch replays only the dirty qwords");
        REQUIRE(run.after == dirtyExit(run.before, false));
    };

    // The tiled and dirty consumes and the wrappers start off, whatever their defaults.
    const DrawConsumeCvars cvars;
    REXCVAR_SET(native_consume_indexed_buffer, true);
    DEV_CVAR_SET(native_original_census, true);
    ringStubsValidatedDevice.store(kGraphics);
    ringStubsActive.store(true);
    DEV_DO(TakeIndexedBufferConsumeCounts());
    DEV_DO(TakeCensusCounts());

    // Dirty qwords are cleared in full; the cursor stays.
    const auto numbered = dispatcher.NumberedThrough();
    const auto consumed = draw([](std::vector<std::uint8_t>& memory)
                               {
                                   store(memory.data(), kGraphics + 0x00, 0x00000001);
                                   store(memory.data(), kGraphics + 0x14, 0x00000401);
                                   store(memory.data(), kGraphics + 0x30, 0x5000);
                               });
#if REREVVED_DEVELOPER
    const auto    counts = TakeIndexedBufferConsumeCounts();
    std::uint64_t fell   = 0;
    for (const auto count : counts.fallback)
        fell += count;
#endif
    UNSCOPED_INFO("an admitted root skips Original and counts as consumed");
    REQUIRE((consumed.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(fell == 0)));
    UNSCOPED_INFO("the census counts the consumed root once");
    REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), CensusEntry::IndexedBuffer, true, std::nullopt)));
    {
        // A refusal runs Original once, and the fallback counter names the reason.
        const auto refused = draw(none, false);
        DEV_DO(TakeIndexedBufferConsumeCounts());
        UNSCOPED_INFO("the census counts a refused root as one Original");
        REQUIRE((refused.originals == 1 && DEV_CHECK(censusOnce(TakeCensusCounts(), CensusEntry::IndexedBuffer, false, CensusCause::Refused))));
    }
    UNSCOPED_INFO("a consumed root replays only the dirty qwords and no register");
    REQUIRE((consumed.after == dirtyExit(consumed.before, false) && sameRegisters(consumed.ctx, entry(kCaller))));
    UNSCOPED_INFO("a consumed root is still observed, numbered and recorded");
    REQUIRE((consumed.began == 1 && consumed.recorded == 1 && dispatcher.NumberedThrough() == numbered + 1));

    // The thread's stack reach [limit, r1) is tested against the device words and the objects the model reads
    // after the stubs and before any other guest word is read.
    {
        const auto root = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x00, 0x00000001);
            store(memory.data(), kGraphics + 0x14, 0x00000401);
            store(memory.data(), kGraphics + 0x30, 0x5000);
        };
        const auto consumedWith = [&](const auto& rootFn, std::uint32_t limit, std::uint32_t r1)
        {
            stackLimit     = limit;
            const auto run = draw(rootFn, true, kGraphics, r1);
            stackLimit.reset();
#if REREVVED_DEVELOPER
            const auto    counts = TakeIndexedBufferConsumeCounts();
            std::uint64_t fell = 0, others = 0;
            for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
            {
                fell += counts.fallback[i];
                if (i != static_cast<std::size_t>(IndexedBufferFallback::StackOverlap))
                    others += counts.fallback[i];
            }
#endif
            if (run.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(fell == 0))
                return true;
#if REREVVED_DEVELOPER
            UNSCOPED_INFO(std::format("a refused stack runs Original with no replay stores and counts stack_overlap alone (limit {:#x}, r1 {:#x}, originals {}, writes {}):{}", limit, r1, run.originals, run.replayWrites, FormatIndexedBufferConsumeCounts(counts)).c_str());
#else
            UNSCOPED_INFO(std::format("a refused stack runs Original with no replay stores (limit {:#x}, r1 {:#x}, originals {}, writes {})", limit, r1, run.originals, run.replayWrites).c_str());
#endif
            REQUIRE((run.originals == 1 && run.replayWrites == 0 && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::StackOverlap)] == 1) && DEV_CHECK(others == 0)));
            return false;
        };
        const auto consumedAt = [&](std::uint32_t limit, std::uint32_t r1)
        {
            return consumedWith(root, limit, r1);
        };
        // The footprint is pinned here, so the edges below test the constants and not themselves.
        UNSCOPED_INFO("the IndexedBuffer footprint is nothing above r1 and the device up to G+0x33B4");
        REQUIRE((kIndexedBufferStackFootprint.above == 0 && kIndexedBufferStackFootprint.deviceSpan == 0x33B4 && kIndexedBufferDeviceSpan == 0x33B4));
        requireStackEdges("IndexedBuffer", kGraphics, kIndexedBufferDeviceSpan, kIndexedBufferStackFootprint.above, consumedAt);
        UNSCOPED_INFO("the IndexedBuffer frame is the entry function's 208 bytes (g148:13093)");
        REQUIRE(kIndexedBufferStackFootprint.frame == 208);
        requireFrameEdges("IndexedBuffer", kIndexedBufferStackFootprint.frame, consumedAt);

        // The objects the device words name, moved clear of the device block: the vertex shader's flag word and
        // its two fetch records, and the declaration's fields.
        {
            constexpr std::uint32_t kVs = 0x5000, kDecl = 0x6000;
            const auto              moved = [&](std::vector<std::uint8_t>& memory)
            {
                root(memory);
                store(memory.data(), kGraphics + 0x3198, kVs);
                store(memory.data(), kGraphics + 0x2E2C, kDecl);
            };
            const auto movedAt = [&](std::uint32_t limit, std::uint32_t r1)
            {
                return consumedWith(moved, limit, r1);
            };
            UNSCOPED_INFO("the moved objects are consumed on a clear stack");
            REQUIRE(movedAt(kStack - 0x400, kStack));
            requireObjectEdges("IndexedBuffer VS flags", kVs + 872, 4, 0, kIndexedBufferStackFootprint.frame, movedAt);
            requireObjectEdges("IndexedBuffer VS record 0", kVs + 40, 24, 0, kIndexedBufferStackFootprint.frame, movedAt);
            requireObjectEdges("IndexedBuffer VS record 1", kVs + 456, 24, 0, kIndexedBufferStackFootprint.frame, movedAt);
            requireObjectEdges("IndexedBuffer declaration", kDecl + 32, 20, 0, kIndexedBufferStackFootprint.frame, movedAt);
        }

        // Unknown bounds are refused as stack_overlap.
        {
            const auto unknown = [&](const std::function<void(std::vector<std::uint8_t>&)>& edit)
            {
                const auto run = draw([&](std::vector<std::uint8_t>& memory)
                                      {
                                          root(memory);
                                          edit(memory);
                                      },
                                      true,
                                      kGraphics,
                                      kStack);
#if REREVVED_DEVELOPER
                const auto counts = TakeIndexedBufferConsumeCounts();
#endif
                return run.originals == 1 && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::StackOverlap)] == 1);
            };
            UNSCOPED_INFO("a zero limit is refused");
            REQUIRE(unknown([](std::vector<std::uint8_t>& m)
                            {
                                store(m.data(), kPcr + 0x74, 0);
                            }));
            UNSCOPED_INFO("a base below r1 is refused");
            REQUIRE(unknown([](std::vector<std::uint8_t>& m)
                            {
                                store(m.data(), kPcr + 0x70, kStack - 0x800);
                            }));
            UNSCOPED_INFO("a limit above r1 is refused");
            REQUIRE(unknown([](std::vector<std::uint8_t>& m)
                            {
                                store(m.data(), kPcr + 0x74, kStack + 4);
                            }));
            UNSCOPED_INFO("an inverted range is refused");
            REQUIRE(unknown([](std::vector<std::uint8_t>& m)
                            {
                                store(m.data(), kPcr + 0x74, 0x90000000U);
                            }));
        }

        // The regression: Original's entry frame stores its back chain at r1 - 208 (stwu g148:13093).
        // Over the dirty word G+0x14 it changes a word the model reads, so the root is refused.
        constexpr std::uint32_t r1     = kGraphics + 0x14 + 208;
        auto                    memory = guestMemory();
        root(memory);
        const auto word = load(memory.data(), kGraphics + 0x14);
        store(memory.data(), r1 - 208, r1);
        UNSCOPED_INFO("Original's back chain store changes the dirty word");
        REQUIRE(load(memory.data(), kGraphics + 0x14) != word);
        requireFallback(draw(root, true, kGraphics, r1), IndexedBufferFallback::StackOverlap, "a frame over G+0x14 runs Original");

        // The order: the dispatcher, the nesting and the stubs come first; the stack comes before
        // the tiling gate.
        requireFallback(draw(root, false, kGraphics, kGraphics + 0x40), IndexedBufferFallback::Dispatcher, "a root without a dispatcher is reported before the stack");
        ringStubsValidatedDevice.store(0);
        requireFallback(draw(root, true, kGraphics, kGraphics + 0x40), IndexedBufferFallback::Stubs, "ring stubs that have not checked the device are reported before the stack");
        ringStubsValidatedDevice.store(kGraphics);
        requireFallback(draw([&](std::vector<std::uint8_t>& memory)
                             {
                                 root(memory);
                                 store(memory.data(), kGraphics + 0x2ABC, 0x21000000);
                             },
                             true,
                             kGraphics,
                             kGraphics + 0x40),
                        IndexedBufferFallback::StackOverlap,
                        "the stack is reported before the tiling gate");

        // Device blocks ending at 2^32 wrap; one address before does not.
        constexpr std::uint32_t kFirstWrapping = 0xFFFFFFFFU - 0x33B4U + 1;
        static_assert(kFirstWrapping == 0xFFFFCC4C && kIndexedBufferDeviceSpan == 0x33B4);
        for (const std::optional<std::uint32_t> pcr : { std::optional<std::uint32_t>{}, std::optional<std::uint32_t>{ 0 } })
        {
            pcrRegister = pcr;
            for (const std::uint32_t wrapping : { 0xFFFFFFFCU, 0xFFFFF000U, kFirstWrapping, kFirstWrapping + 4 })
            {
                ringStubsValidatedDevice.store(wrapping);
                requireFallback(draw(none, true, wrapping, kGraphics + 0x40), IndexedBufferFallback::Unreadable, "a device whose block wraps is unreadable, not a stack overlap, whatever the stack bounds");
            }
        }
        pcrRegister.reset();
        // One device before it is a device: the unknown bounds are a stack overlap, ahead of its unreadable words.
        pcrRegister = 0;
        ringStubsValidatedDevice.store(kFirstWrapping - 4);
        requireFallback(draw(none, true, kFirstWrapping - 4, kGraphics + 0x40), IndexedBufferFallback::StackOverlap, "the last device that fits is tested against the stack bounds");
        pcrRegister.reset();
        ringStubsValidatedDevice.store(kGraphics);
    }

    // The fallbacks, each from the consumed case with one condition broken.
    auto run = draw(none, false);
    requireFallback(run, IndexedBufferFallback::Dispatcher, "a root without a dispatcher runs Original");
    UNSCOPED_INFO("no dispatcher observes it");
    REQUIRE(run.began == 0);

    nestBuffer                     = true;
    const auto originalsBeforeNest = bufferOriginals.load();
    {
        auto memory = guestMemory();
        auto ctx    = entry(0x82303E90);
        install(dispatcher);
        sub_826A3568(ctx, memory.data());
        remove();
    }
    nestBuffer = false;
    UNSCOPED_INFO("a draw nested in another observed draw runs Original once");
    REQUIRE(bufferOriginals.load() - originalsBeforeNest == 1);
    {
#if REREVVED_DEVELOPER
        const auto nested = TakeIndexedBufferConsumeCounts();
        UNSCOPED_INFO("a draw nested in another observed draw runs Original");
        REQUIRE((nested.consumed == 0 && nested.fallback[static_cast<std::size_t>(IndexedBufferFallback::Nested)] == 1));
#endif
    }

    // Unpublished services: Original runs and the root is not even counted as a fallback.
    ringStubsActive.store(false);
    run = draw(none);
    {
#if REREVVED_DEVELOPER
        const auto    inert = TakeIndexedBufferConsumeCounts();
        std::uint64_t fell  = 0;
        for (const auto count : inert.fallback)
            fell += count;
#endif
        UNSCOPED_INFO("unpublished ring stubs run Original and count nothing");
        REQUIRE((run.originals == 1 && DEV_CHECK(inert.consumed == 0) && DEV_CHECK(fell == 0)));
    }
    ringStubsActive.store(true);
    ringStubsValidatedDevice.store(0);
    run = draw(none);
    requireFallback(run, IndexedBufferFallback::Stubs, "ring stubs that have not checked the device run Original");
    ringStubsValidatedDevice.store(kGraphics);

    for (const std::uint32_t tiling : { 0x21000000U, 0x01000000U, 0x20000000U })
    {
        run = draw([&](std::vector<std::uint8_t>& memory)
                   {
                       store(memory.data(), kGraphics + 0x2ABC, tiling);
                   });
        requireFallback(run, IndexedBufferFallback::Tiling, "a set tiling byte runs Original");
    }

    ringStubsValidatedDevice.store(kEdge);
    run = draw(none, true, kEdge);
    requireFallback(run, IndexedBufferFallback::Unreadable, "an unreadable tiling word runs Original");
    ringStubsValidatedDevice.store(kGraphics);

    for (const std::uint32_t dirty : { 0x00020000U, 0x00100000U, 0x001E0000U, 0xFFFFFFFFU })
    {
        run = draw([&](std::vector<std::uint8_t>& memory)
                   {
                       store(memory.data(), kGraphics + 0x14, dirty);
                   });
        requireFallback(run, IndexedBufferFallback::StateDirty, "a dirty bit of 0x1E0000 runs Original");
    }

    // native_consume_indexed_buffer_dirty: the fixture names VS 0x2000 and PS 0x2400.
    REXCVAR_SET(native_consume_indexed_buffer_dirty, true);
    const auto dirtyRoot = [&](std::uint32_t dirty, auto&& adjust)
    {
        return draw([&](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, dirty);
                        adjust(memory);
                    });
    };
    const auto modeControl = [](std::uint32_t value)
    {
        return [=](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x2954, value);
        };
    };
    const auto dirtyNumbered = dispatcher.NumberedThrough();
    const auto dirtyConsumed = dirtyRoot(0x00020000,
                                         [](std::vector<std::uint8_t>& memory)
                                         {
                                             store(memory.data(), kGraphics + 0x00, 0x00000001);
                                             store(memory.data(), kGraphics + 0x30, 0x5000);
                                         });
    requireConsumed(dirtyConsumed, false, true, "a dirty root whose guards hold skips Original and counts as consumed dirty");
    UNSCOPED_INFO("a consumed dirty root replays only the dirty qwords, so its dirty qwords are zero");
    REQUIRE((dirtyConsumed.after == dirtyExit(dirtyConsumed.before, false) && sameRegisters(dirtyConsumed.ctx, entry(kCaller))));
    UNSCOPED_INFO("a consumed dirty root is still observed, numbered and recorded");
    REQUIRE((dirtyConsumed.began == 1 && dirtyConsumed.recorded == 1 && dispatcher.NumberedThrough() == dirtyNumbered + 1));

    // RB_MODECONTROL: with a PS and dirty 0x100000 the update stores mode 4.
    run = dirtyRoot(0x00100000, modeControl(0));
    requireFallback(run, IndexedBufferFallback::DirtyMode, "a PS root whose Original would store mode 4 runs Original");
    run = dirtyRoot(0x00100000, modeControl(0xFFFFFFFC));
    requireConsumed(run, false, true, "a PS root already in mode 4 is consumed whatever the other mode bits");
    run = dirtyRoot(0x00080000, modeControl(5));
    requireConsumed(run, false, true, "without dirty 0x100000 a PS root does not store the mode");
    // Without a PS the update stores mode 5 whatever the dirty bit.
    const auto noPixel = [](std::uint32_t mode)
    {
        return [=](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x3194, 0);
            store(memory.data(), kGraphics + 0x2954, mode);
        };
    };
    run = dirtyRoot(0x00020000, noPixel(4));
    requireFallback(run, IndexedBufferFallback::DirtyMode, "a root without a PS whose Original would store mode 5 runs Original");
    run = dirtyRoot(0x00020000, noPixel(5));
    requireConsumed(run, false, true, "a root without a PS already in mode 5 is consumed");
    // The mode fold: outside the device span, with all-zero masks a fetch hit and the model words at offset zero.
    {
        using Prepare               = std::function<void(std::vector<std::uint8_t>&)>;
        constexpr std::uint32_t kVs = 0x4C00, kPs = 0x5200, kDecl = 0x5400, kVsModel = kVs + 0x100 + 0x368, kPsModel = kPs + 0x100 + 0x28;
        const auto              fold = [&](std::uint32_t dirty, const Prepare& adjust)
        {
            return dirtyRoot(dirty,
                             [&](std::vector<std::uint8_t>& m)
                             {
                                 store(m.data(), kGraphics + 0x3198, kVs);
                                 store(m.data(), kGraphics + 0x3194, kPs);
                                 store(m.data(), kGraphics + 0x2E2C, kDecl);
                                 store(m.data(), kGraphics + 0x2954, 0xFFFFFFF8);
                                 store(m.data(), kGraphics + 0x2A9C, 7);
                                 store(m.data(), kGraphics + 0x30F0, 0x11223344);
                                 store(m.data(), kGraphics + 0x30F4, 0x55667788);
                                 store(m.data(), kGraphics + 0x30F8, 0x99AABBCC);
                                 store(m.data(), kGraphics + 0x30FC, 0xDDEEFF00);
                                 store(m.data(), kGraphics + 0x34C0, 1);
                                 store(m.data(), kVsModel + 8, 0x0A);
                                 store(m.data(), kVsModel + 0xC, 0x0B);
                                 store(m.data(), kPs + 0x40, 0x100);
                                 store(m.data(), kVs + 0x380, 0x100);
                                 store(m.data(), kPsModel + 8, 0x100);
                                 store(m.data(), kPsModel + 0xC, 0x200);
                                 store(m.data(), kPsModel + 0x18, 0x300);
                                 if (adjust)
                                     adjust(m);
                             });
        };
        const auto folded = [](const Run& foldRun, std::optional<std::uint32_t> shadow28, std::uint32_t control, std::uint32_t shadow24, std::uint32_t shadow20, std::uint32_t stampAddress)
        {
            auto expected = dirtyExit(foldRun.before, false);
            if (shadow28)
                store(expected.data(), kGraphics + 0x2928, *shadow28);
            store(expected.data(), kGraphics + 0x2954, control);
            store(expected.data(), kGraphics + 0x2E38, 0x11223344);
            store(expected.data(), kGraphics + 0x2E3C, 0x55667788);
            store(expected.data(), kGraphics + 0x2E40, 0x99AABBCC);
            store(expected.data(), kGraphics + 0x2E44, 0xDDEEFF00);
            store(expected.data(), kGraphics + 0x2924, shadow24);
            store(expected.data(), kGraphics + 0x2920, shadow20);
            store(expected.data(), stampAddress, 7);
            return foldRun.after == expected;
        };
        const auto refused = [&](const Prepare& adjust, ModeFoldGuard guard, const char* message, std::uint32_t dirty = 0x00100000)
        {
            const auto denied = fold(dirty, adjust);
#if REREVVED_DEVELOPER
            const auto counts = TakeIndexedBufferConsumeCounts();
#endif
            UNSCOPED_INFO(message);
            REQUIRE((denied.originals == 1 && denied.replayWrites == 0 && DEV_CHECK(counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::DirtyMode)] == 1) &&
                     DEV_CHECK(counts.modeFoldRefused[static_cast<std::size_t>(guard)] == 1)));
        };

        auto foldRun = fold(0x00100000, {});
        UNSCOPED_INFO("a live PS toggle preserves upper G+0x2954 and replays the shadows, cached qwords and stamp");
        REQUIRE(folded(foldRun, 0x300, 0xFFFFFFFC, 0x20B, 0x10A, kVs + 64));
        requireConsumed(foldRun, false, true, "a folded live PS root is consumed dirty");

        const auto alternate = [](std::vector<std::uint8_t>& m)
        {
            store(m.data(), kGraphics + 0x3194, 0);
            store(m.data(), kVs + 872, kIndexedBufferVertexAlternate);
            store(m.data(), kVs + 0x388, 0x10);
            store(m.data(), kVs + 0x10 + 0x368 + 8, 0x0C);
            store(m.data(), kVs + 0x10 + 0x368 + 0xC, 0x0D);
        };
        foldRun = fold(0x00020000, alternate);
        UNSCOPED_INFO("a null PS toggle takes the alternate model and record, with no G+0x2928");
        REQUIRE(folded(foldRun, std::nullopt, 0xFFFFFFFD, 0x0D, 0x0C, kVs + 416 + 64));
        requireConsumed(foldRun, false, true, "a folded null PS root is consumed dirty");

        REXCVAR_SET(native_consume_indexed_buffer_tiled, true);
        foldRun = fold(0x00100000,
                       [](std::vector<std::uint8_t>& m)
                       {
                           store(m.data(), kGraphics + kIndexedBufferModeWord, 0x21000000);
                           store(m.data(), kGraphics + 0x33B0, 0x1234);
                       });
        UNSCOPED_INFO("a tiled record folds the same way");
        REQUIRE(folded(foldRun, 0x300, 0xFFFFFFFC, 0x20B, 0x10A, kVs + 64));
        requireConsumed(foldRun, true, true, "a folded tiled record is consumed tiled and dirty");
        REXCVAR_SET(native_consume_indexed_buffer_tiled, false);

        const auto word = [](std::uint32_t address, std::uint32_t value)
        {
            return [=](std::vector<std::uint8_t>& m)
            {
                store(m.data(), address, value);
            };
        };
        refused(word(kGraphics + kIndexedBufferModeWord, kIndexedBufferZPrepass), ModeFoldGuard::ZPrepass, "a Z prepass runs Original");
        refused(word(kGraphics + kIndexedBufferModeWord, 8), ModeFoldGuard::ColorCopy, "G+0x2ABF bit 8 runs Original");
        refused(word(kGraphics + kIndexedBufferModeWord, kIndexedBufferFetchCommandBuffer), ModeFoldGuard::Route, "G+0x2ABE bit 0x80 runs Original");
        refused(word(kGraphics + kIndexedBufferModeWord, kIndexedBufferFetchNoPatch), ModeFoldGuard::Route, "G+0x2ABC bit 0x80 runs Original");
        refused(word(kVsModel + 0x14, 1), ModeFoldGuard::Route, "a linkage difference runs Original");
        refused(word(kGraphics + 0x2E2C, 0), ModeFoldGuard::Route, "no declaration runs Original");
        refused(word(kVs + 872, kIndexedBufferVertexNoPatch), ModeFoldGuard::Route, "VS flag 0x40 runs Original");
        refused(word(kDecl + 48, 0x1234), ModeFoldGuard::Miss, "a tag miss runs Original");
        refused(
            [](std::vector<std::uint8_t>& m)
            {
                store(m.data(), kGraphics + 0x34C0, 0);
                store(m.data(), kPs + 0x28, 0x10);
            },
            ModeFoldGuard::Import,
            "an unbound import flag runs Original");
        refused(word(kPsModel + 8, 0x20000000), ModeFoldGuard::Sticky, "a PS that sets the sticky bit runs Original");
        refused(word(kGraphics + 0x3198, 0x2000), ModeFoldGuard::Extent, "a VS inside the device block runs Original");
        const auto listed = [](std::uint32_t header)
        {
            return [=](std::vector<std::uint8_t>& m)
            {
                store(m.data(), header + 0x14, 0x40);
                store(m.data(), header + 0x40 + 0x10, 4);
                store(m.data(), header + 0x40 + 0x14, 1);
            };
        };
        foldRun = fold(0x00100000,
                       [&](std::vector<std::uint8_t>& m)
                       {
                           listed(kPs + 0x28)(m);
                           listed(kVs + 0x368)(m);
                       });
        UNSCOPED_INFO("the 0x826ADB98 records are ring packets a consume omits");
        REQUIRE(folded(foldRun, 0x300, 0xFFFFFFFC, 0x20B, 0x10A, kVs + 64));
        requireConsumed(foldRun, false, true, "a toggled root with shader records is consumed");

        // A toggle stamps the entry fence, and Original wraps before the stamp when the cursor G+0x30 is above the soft limit
        // G+0x38 (unsigned); the cursor at or below the limit is folded as before.
        const auto ring = [](std::uint32_t cursor, std::uint32_t soft)
        {
            return [=](std::vector<std::uint8_t>& m)
            {
                store(m.data(), kGraphics + 0x30, cursor);
                store(m.data(), kGraphics + 0x38, soft);
            };
        };
        const auto nullPs = [&](const Prepare& more)
        {
            return [&, more](std::vector<std::uint8_t>& m)
            {
                store(m.data(), kGraphics + 0x3194, 0);
                more(m);
            };
        };
        foldRun = fold(0x00100000, ring(0x100, 0x104));
        UNSCOPED_INFO("a live PS toggle with the cursor one word below the soft limit is folded");
        REQUIRE(folded(foldRun, 0x300, 0xFFFFFFFC, 0x20B, 0x10A, kVs + 64));
        requireConsumed(foldRun, false, true, "a live PS toggle below the soft limit is consumed");
        foldRun = fold(0x00100000, ring(0x100, 0x100));
        UNSCOPED_INFO("a live PS toggle with the cursor at the soft limit is folded");
        REQUIRE(folded(foldRun, 0x300, 0xFFFFFFFC, 0x20B, 0x10A, kVs + 64));
        requireConsumed(foldRun, false, true, "a live PS toggle at the soft limit is consumed");
        refused(ring(0x100, 0xFC), ModeFoldGuard::Ring, "a live PS toggle with the cursor one word above the soft limit runs Original");
        refused(ring(4, 0), ModeFoldGuard::Ring, "a live PS toggle above a soft limit of zero runs Original");
        refused(ring(0x80000000, 0x100), ModeFoldGuard::Ring, "the soft limit compare is unsigned");
        foldRun = fold(0x00020000, nullPs(ring(0x100, 0x104)));
        UNSCOPED_INFO("a null PS toggle with the cursor below the soft limit is folded");
        REQUIRE(folded(foldRun, std::nullopt, 0xFFFFFFFD, 0x0B, 0x0A, kVs + 64));
        requireConsumed(foldRun, false, true, "a null PS toggle below the soft limit is consumed");
        foldRun = fold(0x00020000, nullPs(ring(0x100, 0x100)));
        UNSCOPED_INFO("a null PS toggle with the cursor at the soft limit is folded");
        REQUIRE(folded(foldRun, std::nullopt, 0xFFFFFFFD, 0x0B, 0x0A, kVs + 64));
        requireConsumed(foldRun, false, true, "a null PS toggle at the soft limit is consumed");
        refused(nullPs(ring(0x100, 0xFC)), ModeFoldGuard::Ring, "a null PS toggle with the cursor above the soft limit runs Original", 0x00020000);
        // An unreadable soft limit is a ring refusal, and only for a toggle no other guard refused.
        dirtyUnreadable = kGraphics + 0x38;
        refused(ring(0x100, 0x104), ModeFoldGuard::Ring, "a live PS toggle with an unreadable soft limit runs Original");
        refused(nullPs(ring(0x100, 0x104)), ModeFoldGuard::Ring, "a null PS toggle with an unreadable soft limit runs Original", 0x00020000);
        refused(word(kPsModel + 8, 0x20000000), ModeFoldGuard::Sticky, "an earlier guard keeps its reason when the soft limit is unreadable");
        dirtyUnreadable.reset();
        refused(
            [&](std::vector<std::uint8_t>& m)
            {
                ring(0x100, 0xFC)(m);
                word(kPsModel + 8, 0x20000000)(m);
            },
            ModeFoldGuard::Sticky,
            "an earlier guard keeps its reason with the cursor above the soft limit");
        refused(
            [&](std::vector<std::uint8_t>& m)
            {
                ring(0x100, 0xFC)(m);
                word(kDecl + 48, 0x1234)(m);
            },
            ModeFoldGuard::Miss,
            "a tag miss keeps its reason with the cursor above the soft limit");

        // A primary miss on a linkage difference, with no toggle: 0x826ADA38 sets G+0x2ABE bit 0x80, caches the
        // qwords and replaces the frame word's program field, and stores no stamp.
        const auto linkageRow = [](std::vector<std::uint8_t>& m)
        {
            store(m.data(), kGraphics + 0x2954, 0xFFFFFFFC);
            store(m.data(), kDecl + 48, 0x1234);
            store(m.data(), kPsModel + 0x14, 3);
        };
        const auto copied = [](const Run& copyRun, std::optional<std::uint32_t> shadow28)
        {
            auto expected = dirtyExit(copyRun.before, false);
            if (shadow28)
                store(expected.data(), kGraphics + 0x2928, *shadow28);
            store(expected.data(), kGraphics + kIndexedBufferModeWord, kIndexedBufferFetchCommandBuffer);
            store(expected.data(), kGraphics + 0x2E38, 0x11223344);
            store(expected.data(), kGraphics + 0x2E3C, 0x55667788);
            store(expected.data(), kGraphics + 0x2E40, 0x99AABBCC);
            store(expected.data(), kGraphics + 0x2E44, 0xDDEEFF00);
            store(expected.data(), kGraphics + 0x2924, 0x20B);
            store(expected.data(), kGraphics + 0x2920, 0x20010A);
            return copyRun.after == expected;
        };
        foldRun = fold(0x00080000, linkageRow);
        UNSCOPED_INFO("a linkage row replays the G+0x2ABE bit, cached qwords and shadows with no stamp or G+0x2928");
        REQUIRE(copied(foldRun, std::nullopt));
        requireConsumed(foldRun, false, true, "a linkage row is consumed dirty");
        foldRun = fold(0x00180000, linkageRow);
        UNSCOPED_INFO("dirty 0x100000 adds G+0x2928");
        REQUIRE(copied(foldRun, 0x300));
        requireConsumed(foldRun, false, true, "a linkage row with dirty 0x100000 is consumed dirty");
        dirtyUnreadable = kGraphics + 0x38;
        foldRun         = fold(0x00080000, linkageRow);
        dirtyUnreadable.reset();
        UNSCOPED_INFO("a linkage row never reads the soft limit");
        REQUIRE(copied(foldRun, std::nullopt));
        requireConsumed(foldRun, false, true, "a linkage row with an unreadable soft limit is consumed dirty");
        foldRun = fold(0x00080000,
                       [&](std::vector<std::uint8_t>& m)
                       {
                           linkageRow(m);
                           store(m.data(), kGraphics + 0x30, 0x100);
                           store(m.data(), kGraphics + 0x38, 0xFC);
                       });
        UNSCOPED_INFO("a linkage row stores no stamp, so a cursor above the soft limit does not change it");
        REQUIRE(copied(foldRun, std::nullopt));
        requireConsumed(foldRun, false, true, "a linkage row above the soft limit is consumed dirty");
        const auto refusedLinkage = fold(0x00080000,
                                         [&](std::vector<std::uint8_t>& m)
                                         {
                                             linkageRow(m);
                                             store(m.data(), kPsModel + 8, 0x20000000);
                                         });
#if REREVVED_DEVELOPER
        const auto linkageCounts = TakeIndexedBufferConsumeCounts();
#endif
        UNSCOPED_INFO("a failed guard leaves the row a dirty_vertex_fetch refusal");
        REQUIRE((refusedLinkage.originals == 1 && refusedLinkage.replayWrites == 0 && DEV_CHECK(linkageCounts.fallback[static_cast<std::size_t>(IndexedBufferFallback::DirtyVertexFetch)] == 1) &&
                 DEV_CHECK(linkageCounts.modeFoldRefused[static_cast<std::size_t>(ModeFoldGuard::Sticky)] == 1)));
        const auto nullLinkage = fold(0x00080000,
                                      [&](std::vector<std::uint8_t>& m)
                                      {
                                          store(m.data(), kGraphics + 0x2954, 5);
                                          store(m.data(), kGraphics + 0x3194, 0);
                                          store(m.data(), kDecl + 48, 0x1234);
                                          store(m.data(), kVsModel + 0x14, 1);
                                      });
#if REREVVED_DEVELOPER
        const auto nullCounts = TakeIndexedBufferConsumeCounts();
#endif
        UNSCOPED_INFO("a null PS linkage row runs Original");
        REQUIRE((nullLinkage.originals == 1 && DEV_CHECK(nullCounts.modeFoldRefused[static_cast<std::size_t>(ModeFoldGuard::Route)] == 1)));
    }
    // The fetch miss route: a primary reusable miss of dirty bit 0x80000 alone, with the option on. The fixture lies clear of the
    // device block, the stack reach [0x6000, 0x7000) and the ring packets 0x826ADB98 and 0x826AE538 would emit.
    {
        using Prepare               = std::function<void(std::vector<std::uint8_t>&)>;
        constexpr std::uint32_t kVs = 0x44D0, kPs = 0x4B00, kDecl = 0x5200, kCode = 0x5000, kRing = 0x5400, kFence = 0x5900, kMeta = kVs + 0x40 + 872, kPsModel = kPs + 0x80 + 0x28, kId = 0x1234, kIssued = 7,
                                kList = kVs + 872 + 0x200;
        const auto              put   = [](std::vector<std::uint8_t>& m, std::uint32_t at, const std::vector<std::uint8_t>& bytes)
        {
            std::copy(bytes.begin(), bytes.end(), m.begin() + at);
        };
        const auto place = [&](std::vector<std::uint8_t>& m, const FetchMissCase& c, bool livePs)
        {
            const auto                records = hexBytes(c.records), declaration = hexBytes(c.declaration);
            std::vector<std::uint8_t> pattern(c.codeSlots * 12);
            for (std::size_t i = 0; i < pattern.size(); ++i)
                pattern[i] = static_cast<std::uint8_t>(0x40 + i * 7);
            store(m.data(), kGraphics + 0x3198, kVs);
            store(m.data(), kGraphics + 0x3194, livePs ? kPs : 0);
            store(m.data(), kGraphics + 0x2E2C, kDecl);
            store(m.data(), kGraphics + 0x2954, livePs ? 0xFFFFFFFC : 5);
            store(m.data(), kGraphics + 0x2A9C, kIssued);
            store(m.data(), kGraphics + 0x2A90, kFence);
            store(m.data(), kGraphics + 0x30, kRing);
            store(m.data(), kGraphics + 0x34, kRing + 0x200);
            store(m.data(), kGraphics + 0x38, kRing + 0x40);
            store(m.data(), kGraphics + 0x34C0, 1);
            put(m, kGraphics + 0x30F0, hexBytes(c.strides));
            store(m.data(), kVs + 32, kCode);
            put(m, kVs + 68, hexBytes(c.templates));
            store(m.data(), kVs + 896, 0x40);
            store(m.data(), kMeta + 4, c.codeSlots * 12);
            store(m.data(), kMeta + 8, 0x0A);
            store(m.data(), kMeta + 12, 0x0B);
            store(m.data(), kMeta + 28, static_cast<std::uint32_t>(records.size() / 4));
            put(m, kMeta + 36, records);
            store(m.data(), kDecl + 24, static_cast<std::uint32_t>(declaration.size() / 12));
            store(m.data(), kDecl + 48, kId);
            put(m, kDecl + 52, declaration);
            put(m, kCode, pattern);
            put(m, kTableFixture + 0x14, hexBytes(c.swizzle));
            put(m, kTableFixture + 0x28, hexBytes(c.format));
            if (livePs)
            {
                store(m.data(), kPs + 0x40, 0x80);
                store(m.data(), kPsModel + 8, 0x100);
                store(m.data(), kPsModel + 0xC, 0x200);
            }
        };
        // The stores 0x826ADC48 and 0x826ADD88 make, as the generated code names them (see FetchMissReplay).
        const auto expectedAfter = [&](const Run& r, const FetchMissCase& c, bool livePs)
        {
            auto expected = dirtyExit(r.before, false);
            put(expected, kCode, hexBytes(c.expected));
            store(expected.data(), kVs + 40, kId);
            put(expected, kVs + 48, hexBytes(c.strides));
            put(expected, kGraphics + 0x2E38, hexBytes(c.strides));
            store(expected.data(), kGraphics + 0x2924, 0x0B | (livePs ? 0x200U : 0U));
            store(expected.data(), kGraphics + 0x2920, 0x0A | (livePs ? 0x100U : 0U));
            store(expected.data(), kVs + 64, kIssued);
            return expected;
        };
        const auto miss = [&](const FetchMissCase& c, bool livePs, const Prepare& adjust = {}, std::uint32_t dirty = 0x00080000, std::uint32_t limit = 0x6000, std::uint32_t r1 = kStack)
        {
            stackLimit     = limit;
            const auto run = draw(
                [&](std::vector<std::uint8_t>& m)
                {
                    store(m.data(), kGraphics + 0x14, dirty);
                    place(m, c, livePs);
                    if (adjust)
                        adjust(m);
                },
                true,
                kGraphics,
                r1);
            stackLimit.reset();
            return run;
        };
        const auto setWord = [](std::uint32_t address, std::uint32_t value) -> Prepare
        {
            return [=](std::vector<std::uint8_t>& m)
            {
                store(m.data(), address, value);
            };
        };
        const auto both = [](const Prepare& first, const Prepare& second) -> Prepare
        {
            return [=](std::vector<std::uint8_t>& m)
            {
                first(m);
                second(m);
            };
        };
        // Original was skipped, the root counted once as dirty, and the route served it.
        const auto requireServed = [](const Run& served, const char* message)
        {
#if REREVVED_DEVELOPER
            const auto    counts = TakeIndexedBufferConsumeCounts();
            std::uint64_t fell = 0, refused = 0;
            for (const auto count : counts.fallback)
                fell += count;
            for (const auto count : counts.fetchMissRefused)
                refused += count;
#endif
            UNSCOPED_INFO(message);
            REQUIRE((served.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(counts.consumedDirty == 1) && DEV_CHECK(counts.consumedDirtyVertexFetch == 0) &&
                     DEV_CHECK(counts.fetchMissServed == 1) && DEV_CHECK(fell == 0) && DEV_CHECK(refused == 0)));
        };
        // The root kept its Original with no guest store, counted as a dirty vertex fetch refusal and by `reason` alone.
        const auto requireRefused = [&](const char* message, FetchMissRefusal reason, bool livePs, const Prepare& adjust, std::uint32_t dirty = 0x00080000, std::uint32_t limit = 0x6000, std::uint32_t r1 = kStack)
        {
            // What today's route leaves: the option off runs the same Original on the same words.
            REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, false);
            const auto today = miss(kFetchMissCases[0], livePs, adjust, dirty, limit, r1);
            REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, true);
            DEV_DO(TakeIndexedBufferConsumeCounts());
            const auto denied = miss(kFetchMissCases[0], livePs, adjust, dirty, limit, r1);
#if REREVVED_DEVELOPER
            const auto    counts = TakeIndexedBufferConsumeCounts();
            std::uint64_t others = 0;
            for (std::size_t i = 0; i < kFetchMissRefusalCount; ++i)
                if (i != static_cast<std::size_t>(reason))
                    others += counts.fetchMissRefused[i];
#endif
            UNSCOPED_INFO(message);
            REQUIRE((denied.originals == 1 && denied.replayWrites == 0 && denied.after == today.after && DEV_CHECK(counts.consumed == 0) &&
                     DEV_CHECK(counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::DirtyVertexFetch)] == 1) && DEV_CHECK(counts.fetchMissServed == 0) &&
                     DEV_CHECK(counts.fetchMissRefused[static_cast<std::size_t>(reason)] == 1) && DEV_CHECK(others == 0)));
        };

        const struct RemapScope
        {
            RemapScope()
            {
                remapTables = true;
            }

            ~RemapScope()
            {
                remapTables = false;
            }
        } remap;

        DEV_DO(TakeIndexedBufferConsumeCounts());
        const auto off = miss(kFetchMissCases[0], false);
#if REREVVED_DEVELOPER
        {
            // One drain after the root: the counters requireFallback would take are asserted here instead.
            const auto counts = TakeIndexedBufferConsumeCounts();
            UNSCOPED_INFO("with the option off a primary miss keeps its Original as before, with no stores and no fetch miss counter");
            REQUIRE((counts.fetchMissServed == 0 && counts.fetchMissFailed == 0 && counts.consumed == 0 &&
                     counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::DirtyVertexFetch)] == 1 &&
                     std::all_of(counts.fetchMissRefused.begin(), counts.fetchMissRefused.end(), [](std::uint64_t n)
                                 {
                                     return n == 0;
                                 })));
        }
#endif
        REQUIRE((off.originals == 1 && off.replayWrites == 0));

        REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, true);
        for (const bool livePs : { false, true })
            for (const auto& c : kFetchMissCases)
            {
                const auto served = miss(c, livePs);
                UNSCOPED_INFO("a primary reusable miss replays the patch, the record, the cache and the stamp in one consume");
                REQUIRE((served.after == expectedAfter(served, c, livePs) && sameRegisters(served.ctx, entry(kCaller))));
                requireServed(served, "a served miss is consumed dirty and counted served");
                UNSCOPED_INFO("the served root is still observed, numbered and recorded");
                REQUIRE((served.began == 1 && served.recorded == 1));

                // The replayed state is what a later draw is judged by: the record, tag and keys now hit under the native
                // predicate (CheckIndexedBufferDirtyState). This does not run a guest Original on the replayed state.
                const auto again = dirtyRoot(0x00080000,
                                             [&](std::vector<std::uint8_t>& m)
                                             {
                                                 m = served.after;
                                                 store(m.data(), kGraphics + 0x14, 0x00080000);
                                             });
                UNSCOPED_INFO("the second draw with the same stride is a cache hit under the native predicate, not the guest's");
                REQUIRE((CheckIndexedBufferDirtyState(readFixture, again.before.data(), kGraphics, 0x00080000) == IndexedBufferDirtyState::Holds));
#if REREVVED_DEVELOPER
                REQUIRE((ClassifyFetchRoute(readFixture, again.before.data(), kGraphics, std::nullopt) == FetchRoute::Hit));
                const auto hitCounts = TakeIndexedBufferConsumeCounts();
                REQUIRE((hitCounts.consumed == 1 && hitCounts.fetchMissServed == 0 && hitCounts.consumedDirty == 1));
#endif
                REQUIRE((again.originals == 0 && again.after == dirtyExit(again.before, false)));
            }

        // Original wraps before its first ring word when the cursor G+0x30 is above the soft limit G+0x38 (unsigned).
        const auto served = [&](const char* message, const Prepare& adjust)
        {
            const auto run = miss(kFetchMissCases[0], false, adjust);
            UNSCOPED_INFO(message);
            REQUIRE(run.after == expectedAfter(run, kFetchMissCases[0], false));
            requireServed(run, message);
        };
        served("a cursor one word below the limit is served", setWord(kGraphics + 0x38, kRing + 4));
        served("a cursor at the limit is served", setWord(kGraphics + 0x38, kRing));
        requireRefused("a cursor one word above the limit runs Original", FetchMissRefusal::Ring, false, setWord(kGraphics + 0x38, kRing - 4));
        requireRefused("a cursor above a limit of zero runs Original", FetchMissRefusal::Ring, false, setWord(kGraphics + 0x38, 0));
        // The list is still read: each entry's head and the word after it.
        served("two listed packets with no ring room are served",
               [&](std::vector<std::uint8_t>& m)
               {
                   store(m.data(), kVs + 892, 0x200);
                   store(m.data(), kList + 16, 16);
                   store(m.data(), kList + 20, 0x00040001);
                   store(m.data(), kList + 28, 0x00040001);
                   store(m.data(), kGraphics + 0x38, kRing);
               });

        // The same physical page through two mirror views is two addresses to an address-only overlap test.
        {
            const std::uint64_t mirrored[]{ 0xA0001000, 0xA0001010, 0xC0001000, 0xC000100F };
            const std::uint64_t sameView[]{ 0xA0001000, 0xA0001010, 0xA0002000 };
            const std::uint64_t mixedLow[]{ 0xA0001000, 0x00005000 };
            const std::uint64_t lowOnly[]{ 0x00001000, 0x40005000, 0x82091394 };
            UNSCOPED_INFO("a set with the 0xA and 0xC views of one page is mixed; one view, a mirror view with low addresses, or none is not");
            REQUIRE((GuestAddressesMixViews(mirrored) && !GuestAddressesMixViews(mixedLow) && !GuestAddressesMixViews(sameView) && !GuestAddressesMixViews(lowOnly)));
        }

        // Each refusal leaves guest memory untouched and counts its own reason.
        requireRefused("another dirty bit runs Original", FetchMissRefusal::Dirty, true, {}, 0x00180000);
#if REREVVED_DEVELOPER
        // The dirty-set diagnostics count where the route is reached and change no decision: the option off keeps the same Original
        // and the same guest bytes, and each refusal stays a dirty refusal.
        {
            const auto sum = [](const auto& values)
            {
                std::uint64_t total = 0;
                for (const auto value : values)
                    total += value;
                return total;
            };
            const auto diagnose = [&](const char* message, std::uint32_t dirty, std::size_t next, std::size_t hiz)
            {
                REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, false);
                const auto today = miss(kFetchMissCases[0], false, {}, dirty);
                REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, true);
                const auto offCounts = TakeIndexedBufferConsumeCounts();
                UNSCOPED_INFO(message);
                REQUIRE((sum(offCounts.fetchMissDirtySet) == 0 && sum(offCounts.fetchMissNext) == 0 && sum(offCounts.fetchMissHiz) == 0 && sum(offCounts.dirtyModeSet) == 0));
                const auto run    = miss(kFetchMissCases[0], false, {}, dirty);
                const auto counts = TakeIndexedBufferConsumeCounts();
                const auto key    = (dirty & kIndexedBufferDirtyLowMask) >> 17;
                UNSCOPED_INFO(message);
                REQUIRE((run.originals == 1 && run.replayWrites == 0 && run.after == today.after && counts.consumed == 0));
                REQUIRE((counts.fetchMissDirtySet[key] == 1 && sum(counts.fetchMissDirtySet) == 1 && counts.fetchMissRefused[static_cast<std::size_t>(FetchMissRefusal::Dirty)] == 1));
                REQUIRE((counts.fetchMissNext[next] == 1 && sum(counts.fetchMissNext) == 1));
                REQUIRE((hiz < kFetchMissHizCount ? counts.fetchMissHiz[hiz] == 1 && sum(counts.fetchMissHiz) == 1 : sum(counts.fetchMissHiz) == 0));
                REQUIRE(sum(counts.dirtyModeSet) == 0);
            };
            // The served miss counts its set and has no next reason to give; no other dirty set is counted.
            DEV_DO(TakeIndexedBufferConsumeCounts());
            const auto servedRun = miss(kFetchMissCases[0], false);
            const auto servedSet = TakeIndexedBufferConsumeCounts();
            UNSCOPED_INFO("a served miss counts the set 0x80000 alone and no next reason");
            REQUIRE((servedRun.originals == 0 && servedSet.fetchMissDirtySet[4] == 1 && sum(servedSet.fetchMissDirtySet) == 1 && sum(servedSet.fetchMissNext) == 0 && sum(servedSet.fetchMissHiz) == 0));
            diagnose("0xC0000 is refused as dirty and would have been a reusable miss", 0x000C0000, 0, kFetchMissHizCount);
            diagnose("0xA0000 is refused as dirty and would pass with the HIZ prefix", 0x000A0000, 4, 3);
            diagnose("0x180000 is refused as dirty and would have been a reusable miss", 0x00180000, 0, kFetchMissHizCount);
        }
#endif
        requireRefused("a Z prepass runs Original", FetchMissRefusal::ZPrepass, false, setWord(kGraphics + kIndexedBufferModeWord, kIndexedBufferZPrepass));
        requireRefused("the alternate variant runs Original", FetchMissRefusal::Variant, false, setWord(kVs + 872, kIndexedBufferVertexAlternate));
        requireRefused("an unbound import flag runs Original", FetchMissRefusal::Import, false, both(setWord(kGraphics + 0x34C0, 0), setWord(kVs + 872, 0x10)));
        requireRefused("a PS that sets the sticky bit runs Original", FetchMissRefusal::Sticky, true, setWord(kPsModel + 8, 0x20000000));
        requireRefused("a declaration without an ID runs Original", FetchMissRefusal::FreshId, false, both(setWord(kDecl + 48, 0), setWord(kVs + 40, 0x77)));
        requireRefused("a record in flight runs Original", FetchMissRefusal::Busy, false, setWord(kVs + 64, 5));
        requireRefused("too little stack for the patch routine runs Original", FetchMissRefusal::Stack, false, {}, 0x00080000, 0x6C00);
        requireRefused("code over the declaration's tag runs Original", FetchMissRefusal::Alias, false, setWord(kVs + 32, kDecl + 40));
        requireRefused("a progress word in the stack reach runs Original", FetchMissRefusal::Alias, false, setWord(kGraphics + 0x2A90, 0x6800));
        requireRefused("unwritable code runs Original", FetchMissRefusal::Extent, false, setWord(kVs + 32, 0x60));
        requireRefused("an unreadable packet list runs Original", FetchMissRefusal::Extent, false, setWord(kVs + 892, 0x8000));
        requireRefused("a record beyond the code runs Original", FetchMissRefusal::Plan, false, setWord(kMeta + 4, 24));
        // The word after a listed head is read before its packet: a head in the last readable word has none.
        requireRefused("a list entry whose payload is unreadable runs Original", FetchMissRefusal::Extent, false, [&](std::vector<std::uint8_t>& m)
                       {
                           store(m.data(), kVs + 892, 0x7FFC - 20 - 872 - kVs);
                           store(m.data(), 0x7FF8, 8);
                           store(m.data(), 0x7FFC, 0x00040001);
                       });
        // The patch frames reach down to the entry's r1 - 1192. With r1 = G+0x3960 and the limit at its edge the guard's stack
        // reach accepts, and the frames cover the bound flag G+0x34C0 that the replay leaves alone.
        {
            constexpr std::uint32_t kShift = 0x800, kFrameR1 = kGraphics + 0x3960, kFrameLimit = kGraphics + 0x34B8;
            const Prepare           shifted = [&](std::vector<std::uint8_t>& m)
            {
                std::copy_backward(m.begin() + kVs, m.begin() + 0x5A00, m.begin() + 0x5A00 + kShift);
                for (const std::uint32_t at : { kGraphics + 0x3198, kGraphics + 0x2E2C, kGraphics + 0x2A90, kGraphics + 0x30, kGraphics + 0x34, kGraphics + 0x38 })
                    store(m.data(), at, load(m.data(), at) + kShift);
                store(m.data(), kVs + kShift + 32, load(m.data(), kVs + kShift + 32) + kShift);
            };
            requireRefused("frames over the bound flag G+0x34C0 run Original", FetchMissRefusal::Alias, false, shifted, 0x00080000, kFrameLimit, kFrameR1);
        }

        // With the vertex fetch cvar on, a refused miss falls to the earlier skip, with the refusal still counted.
        REXCVAR_SET(native_consume_dirty_vertex_fetch, true);
        {
            const auto skipped = miss(kFetchMissCases[0], false, setWord(kVs + 64, 5));
#if REREVVED_DEVELOPER
            const auto counts = TakeIndexedBufferConsumeCounts();
#endif
            UNSCOPED_INFO("a refused miss under the dirty vertex fetch cvar takes that skip with no patch store and still counts the reason");
            REQUIRE((skipped.originals == 0 && skipped.after == dirtyExit(skipped.before, false) && DEV_CHECK(counts.consumedDirtyVertexFetch == 1) && DEV_CHECK(counts.fetchMissServed == 0) &&
                     DEV_CHECK(counts.fetchMissRefused[static_cast<std::size_t>(FetchMissRefusal::Busy)] == 1)));
        }
        REXCVAR_SET(native_consume_dirty_vertex_fetch, false);
        // A writer that fails a store the preflight proved writable leaves a partial replay: the draw is not counted served,
        // the fault is raised, and the failure is counted by itself.
        {
            static std::atomic<int> faults{ 0 };
            faults = 0;
            SetFetchMissFaultHandler([]() noexcept
                                     {
                                         ++faults;
                                     });
            failWriteAt = kVs + 64;
            DEV_DO(TakeIndexedBufferConsumeCounts());
            const auto broken = miss(kFetchMissCases[0], false);
            failWriteAt.reset();
            SetFetchMissFaultHandler(nullptr);
#if REREVVED_DEVELOPER
            const auto counts = TakeIndexedBufferConsumeCounts();
#endif
            UNSCOPED_INFO("a failed store raises the fault once and is counted failed, never served or consumed");
            REQUIRE((faults == 1 && broken.originals == 0 && DEV_CHECK(counts.fetchMissFailed == 1) && DEV_CHECK(counts.fetchMissServed == 0) && DEV_CHECK(counts.consumed == 0)));
        }
        REXCVAR_SET(native_consume_indexed_buffer_fetch_miss, false);
    }
    // Without a VS the update returns after the HIZ derive.
    run = dirtyRoot(0x001E0000,
                    [](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x3198, 0);
                        store(memory.data(), kGraphics + 0x2954, 0);
                    });
    requireConsumed(run, false, true, "a dirty root without a VS is consumed");

    // G+0x2ABE bit 0x40, reported before a mode toggle.
    run = dirtyRoot(0x00100000,
                    [](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x2ABC, 0x00004000);
                    });
    requireFallback(run, IndexedBufferFallback::DirtyRecorded, "a dirty root with G+0x2ABE bit 0x40 runs Original");
    run = dirtyRoot(0x00020000,
                    [](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x2ABC, 0x00DFBF00);
                    });
    requireConsumed(run, false, true, "other G+0x2ABD and G+0x2ABE bits are no dirty guard");

    // The Z prepass: VS header word +872 bit 0x20 selects the alternate depth-only VS.
    const auto zprepass = [](std::uint32_t flags, std::uint32_t mode)
    {
        return [=](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x2ABC, 0x40000000);
            store(memory.data(), kGraphics + 0x2954, mode);
            store(memory.data(), 0x2000 + 872, flags);
        };
    };
    run = dirtyRoot(0x00020000, zprepass(0x20, 0));
    requireFallback(run, IndexedBufferFallback::DirtyZPrepass, "a dirty Z-prepass root with the alternate depth-only VS runs Original");
    run = dirtyRoot(0x00020000, zprepass(0xFFFFFFDF, 0));
    requireConsumed(run, false, true, "a dirty Z-prepass root without the alternate VS is consumed");
    run = dirtyRoot(0x00100000, zprepass(0x20, 0));
    requireFallback(run, IndexedBufferFallback::DirtyMode, "a mode toggle is reported before the Z prepass");
    run = draw(zprepass(0x20, 0));
    requireConsumed(run, false, false, "a clean Z-prepass root needs no dirty guard");
    run = dirtyRoot(0x00020000,
                    [](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x3198, 0x7FF0);
                    });
    requireConsumed(run, false, true, "the VS header is read only for the Z prepass");
    run = dirtyRoot(0x00020000,
                    [](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x2ABC, 0x40000000);
                        store(memory.data(), kGraphics + 0x3198, 0x7FF0);
                    });
    requireFallback(run, IndexedBufferFallback::Unreadable, "an unreadable VS header word runs Original");
    // A device whose mode word is readable and whose shader words are not.
    constexpr std::uint32_t kShaderEdge = 0x5000;
    ringStubsValidatedDevice.store(kShaderEdge);
    const auto shaderEdge = [&](std::uint32_t modes)
    {
        return draw(
            [&](std::vector<std::uint8_t>& memory)
            {
                store(memory.data(), kShaderEdge + 0x14, 0x00020000);
                store(memory.data(), kShaderEdge + 0x2ABC, modes);
            },
            true,
            kShaderEdge,
            kShaderEdge - 0x1000); // the stack stays clear of this device block (the fixture stack at 0x7000 lies in it)
    };
    run = shaderEdge(0x00004000);
    requireFallback(run, IndexedBufferFallback::DirtyRecorded, "G+0x2ABE bit 0x40 is reported before an unreadable VS word");
    run = shaderEdge(0);
    requireFallback(run, IndexedBufferFallback::Unreadable, "an unreadable VS word runs Original");
    ringStubsValidatedDevice.store(kGraphics);

    // A root with dirty bit 0x80000 consults the VS's vertex fetch cache.
    {
        FetchHarness harness;
        harness.consumed = [&](std::uint32_t dirty, const FetchHarness::Adjust& adjust, std::optional<std::uint32_t>, const char* message)
        {
            requireConsumed(dirtyRoot(dirty, adjust), false, true, message);
        };
        harness.fallback = [&](std::uint32_t dirty, const FetchHarness::Adjust& adjust, std::optional<std::uint32_t>, IndexedBufferFallback reason, const char* message)
        {
            requireFallback(dirtyRoot(dirty, adjust), reason, message);
        };
        testVertexFetchPatch(harness);

        // With native_consume_dirty_vertex_fetch the roots that would patch are consumed, and every
        // other condition of the matrix holds as before. An observer sees exactly those roots.
        {
            static std::atomic<unsigned>      observed{ 0 };
            static std::atomic<std::uint32_t> observedDevice{ 0 };
            static std::atomic<bool>          observedStride{ false };
            observed = 0;
            SetVertexFetchConsumeObserver(+[](const VertexFetchConsume& consume) noexcept
                                          {
                                              ++observed;
                                              observedDevice = consume.graphics;
                                              observedStride = consume.stride != nullptr;
                                          });
            REXCVAR_SET(native_consume_dirty_vertex_fetch, true);
            unsigned     admittedRoots = 0;
            FetchHarness enabled;
            enabled.consumed = harness.consumed;
            enabled.fallback = [&](std::uint32_t dirty, const FetchHarness::Adjust& adjust, std::optional<std::uint32_t>, IndexedBufferFallback reason, const char* message)
            {
                const auto root = dirtyRoot(dirty, adjust);
                if (reason == IndexedBufferFallback::DirtyVertexFetch)
                {
                    requireConsumedFetch(root, message);
                    ++admittedRoots;
                }
                else
                    requireFallback(root, reason, message);
            };
            testVertexFetchPatch(enabled);
            REXCVAR_SET(native_consume_dirty_vertex_fetch, false);
            SetVertexFetchConsumeObserver(nullptr);
            UNSCOPED_INFO("the observer sees each root admitted by the dirty vertex fetch cvar, with the device and no wrapper stride");
            REQUIRE((admittedRoots >= 10 && observed == admittedRoots && observedDevice == kGraphics && !observedStride));

            // The cvar admits nothing without the dirty cvar or the base cvar, and while off keeps the refusal.
            REXCVAR_SET(native_consume_dirty_vertex_fetch, true);
            const auto missRoot = [&]
            {
                return dirtyRoot(0x00080000,
                                 [](std::vector<std::uint8_t>& memory)
                                 {
                                     store(memory.data(), 0x2800 + 48, 0x1234);
                                 });
            };
            requireConsumedFetch(missRoot(), "a root that would patch is consumed with the cvar on");
            REXCVAR_SET(native_consume_indexed_buffer_dirty, false);
            requireFallback(missRoot(), IndexedBufferFallback::StateDirty, "the dirty vertex fetch cvar does not replace the dirty cvar");
            REXCVAR_SET(native_consume_indexed_buffer_dirty, true);
            REXCVAR_SET(native_consume_indexed_buffer, false);
            const auto baseOff = missRoot();
#if REREVVED_DEVELOPER
            const auto counted = TakeIndexedBufferConsumeCounts();
#endif
            UNSCOPED_INFO("with the base cvar off the dirty vertex fetch cvar counts and skips nothing");
            REQUIRE((baseOff.originals == 1 && DEV_CHECK(counted.consumed == 0) && DEV_CHECK(counted.consumedDirtyVertexFetch == 0) && DEV_CHECK(counted.fallback == decltype(counted.fallback){})));
            REXCVAR_SET(native_consume_indexed_buffer, true);
            REXCVAR_SET(native_consume_dirty_vertex_fetch, false);
            requireFallback(missRoot(), IndexedBufferFallback::DirtyVertexFetch, "with the cvar off the root that would patch runs Original");
#if REREVVED_DEVELOPER
            missRoot();
            const auto routed = TakeIndexedBufferConsumeCounts();
            UNSCOPED_INFO("a dirty vertex fetch refusal names the arm its root takes");
            REQUIRE(routed.fetchRoute[static_cast<std::size_t>(FetchRoute::Reusable)] == 1);
#endif
        }

#if REREVVED_DEVELOPER
        {
            constexpr std::uint32_t kVs = 0x2000, kPs = 0x2400, kDecl = 0x2800, kLinkage = kVs + 872 + 20;
            auto                    routes = guestMemory();
            const auto              route  = [&]
            {
                return ClassifyFetchRoute(readFixture, routes.data(), kGraphics, std::nullopt);
            };
            UNSCOPED_INFO("all-zero masks are a primary hit");
            REQUIRE(route() == FetchRoute::Hit);
            {
                const auto hit  = static_cast<std::size_t>(FetchRoute::Hit);
                auto       rows = guestMemory();
                store(rows.data(), kGraphics + kIndexedBufferModeWord, 8);
                UNSCOPED_INFO("a mode row names a live PS, the color-format bit and the fetch arm");
                REQUIRE(ClassifyModeRow(readFixture, rows.data(), kGraphics) == 3 * kFetchRouteCount + hit);
                store(rows.data(), kGraphics + kIndexedBufferModeWord, 0);
                store(rows.data(), kGraphics + kIndexedBufferPixelShaderOffset, 0);
                UNSCOPED_INFO("a mode row names a null PS");
                REQUIRE(ClassifyModeRow(readFixture, rows.data(), kGraphics) == hit);
            }
            store(routes.data(), kDecl + 48, 0x1234);
            UNSCOPED_INFO("a tag miss with no stamp patches in place");
            REQUIRE(route() == FetchRoute::Reusable);
            store(routes.data(), kDecl + 48, 0);
            store(routes.data(), kVs + 40, 1);
            UNSCOPED_INFO("a miss on a declaration with no ID assigns one");
            REQUIRE(route() == FetchRoute::FreshId);
            store(routes.data(), kDecl + 48, 0x1234);
            store(routes.data(), kVs + 64, 0x10);
            store(routes.data(), kGraphics + 0x2A9C, 0x20);
            store(routes.data(), kGraphics + 0x2A90, 0x3000);
            store(routes.data(), 0x3000, 8);
            UNSCOPED_INFO("a stamp past the retired value is in flight");
            REQUIRE(route() == FetchRoute::Busy);
            store(routes.data(), 0x3000, 0x10);
            UNSCOPED_INFO("a retired stamp is reusable");
            REQUIRE(route() == FetchRoute::Reusable);
            store(routes.data(), kVs + 872, 0x40);
            UNSCOPED_INFO("VS flag 0x40 precedes the primary record");
            REQUIRE(route() == FetchRoute::NoPatch);
            store(routes.data(), kVs + 872, 0);
            store(routes.data(), kGraphics + 0x2E2C, 0);
            UNSCOPED_INFO("no declaration precedes the primary record");
            REQUIRE(route() == FetchRoute::NoPatch);
            store(routes.data(), kGraphics + 0x2ABC, 0x00008000);
            UNSCOPED_INFO("byte G+0x2ABE bit 0x80 precedes the declaration");
            REQUIRE(route() == FetchRoute::Sticky);
            store(routes.data(), kLinkage, 1);
            UNSCOPED_INFO("a linkage difference precedes byte G+0x2ABE");
            REQUIRE(route() == FetchRoute::Linkage);
            store(routes.data(), kPs + 40 + 20, 0xFFF80001);
            UNSCOPED_INFO("linkage compares the low 19 bits with a PS");
            REQUIRE(route() == FetchRoute::Sticky);
            store(routes.data(), kGraphics + 0x3194, 0);
            UNSCOPED_INFO("without a PS the VS's low 5 linkage bits decide");
            REQUIRE(route() == FetchRoute::Linkage);
            store(routes.data(), kLinkage, 0x20);
            REQUIRE(route() == FetchRoute::Sticky);
            store(routes.data(), kVs + 872, 0x20);
            store(routes.data(), kVs + 904, 0x100);
            store(routes.data(), kVs + 0x100 + 872 + 20, 1);
            UNSCOPED_INFO("without a PS, VS flag 0x20 selects the alternate linkage word");
            REQUIRE(route() == FetchRoute::Linkage);
            failBegin = kLinkage;
            failEnd   = kLinkage + 4;
            store(routes.data(), kVs + 872, 0);
            UNSCOPED_INFO("an unreadable word the arm depends on is reported");
            REQUIRE(ClassifyFetchRoute(failingReader, routes.data(), kGraphics, std::nullopt) == FetchRoute::Unreadable);
            failBegin = failEnd = 0;
        }
#endif

        // G+0x2ABC bit 0x80 cannot reach a consumed root past the tiling gate, so the guard is checked on its own.
        auto memory = guestMemory();
        store(memory.data(), 0x2830, 0x1234);
        const auto state = [&](std::uint32_t modes, std::optional<std::uint8_t> stream0 = std::nullopt)
        {
            store(memory.data(), kGraphics + 0x2ABC, modes);
            return CheckIndexedBufferDirtyState(readFixture, memory.data(), kGraphics, 0x00080000, stream0);
        };
        UNSCOPED_INFO("a fetch cache miss is a dirty guard");
        REQUIRE(state(0) == IndexedBufferDirtyState::VertexFetch);
        UNSCOPED_INFO("byte G+0x2ABC bit 0x80 stops the in-place patch");
        REQUIRE(state(0x80000000) == IndexedBufferDirtyState::Holds);
        UNSCOPED_INFO("byte G+0x2ABE bit 0x80 stops the in-place patch");
        REQUIRE(state(0x00008000) == IndexedBufferDirtyState::Holds);
        store(memory.data(), 0x2830, 0);
        store(memory.data(), 0x2000 + 40 + 8, 0x8D000000);
        store(memory.data(), 0x2800 + 32, 0xFF000000);
        UNSCOPED_INFO("a stream 0 byte that differs from the record is a miss");
        REQUIRE(state(0) == IndexedBufferDirtyState::VertexFetch);
        UNSCOPED_INFO("a wrapper's stream 0 byte replaces the top byte of G+0x30F0");
        REQUIRE(state(0, 0x8D) == IndexedBufferDirtyState::Holds);
        UNSCOPED_INFO("another wrapper stream 0 byte is a miss");
        REQUIRE(state(0, 0x8E) == IndexedBufferDirtyState::VertexFetch);

        // A mask word that cannot be read, with the tag, record and streams readable.
        UNSCOPED_INFO("the failing reader reads everything outside its window");
        REQUIRE(CheckIndexedBufferDirtyState(failingReader, memory.data(), kGraphics, 0x00080000) == IndexedBufferDirtyState::VertexFetch);
        for (const std::uint32_t mask : { 0x2800U + 32, 0x2800U + 36, 0x2800U + 40, 0x2800U + 44 })
        {
            failBegin = mask;
            failEnd   = mask + 4;
            UNSCOPED_INFO("an unreadable mask word runs Original");
            REQUIRE(CheckIndexedBufferDirtyState(failingReader, memory.data(), kGraphics, 0x00080000) == IndexedBufferDirtyState::Unreadable);
        }
        failBegin = failEnd = 0;
    }

    // The diagnostics come after the dirty guards.
    armShaderHarvest(true);
    run = dirtyRoot(0x00100000, modeControl(0));
    requireFallback(run, IndexedBufferFallback::DirtyMode, "a failed dirty guard is reported before diagnostics");
    run = dirtyRoot(0x00020000, none);
    armShaderHarvest(false);
    if (kDeveloperBuild)
        requireFallback(run, IndexedBufferFallback::Diagnostics, "a shader harvest runs a dirty root's Original");
    else
        requireConsumed(run, false, true, "with no recorder a dirty root is consumed");

    // With the base cvar off the dirty cvar counts and skips nothing.
    REXCVAR_SET(native_consume_indexed_buffer, false);
    run = dirtyRoot(0x00020000, none);
#if REREVVED_DEVELOPER
    const auto dirtyOff = TakeIndexedBufferConsumeCounts();
#endif
    UNSCOPED_INFO("with the base cvar off a dirty root runs Original and nothing is counted");
    REQUIRE((run.originals == 1 && DEV_CHECK(dirtyOff.consumed == 0) && DEV_CHECK(dirtyOff.consumedDirty == 0) && DEV_CHECK(dirtyOff.fallback == decltype(dirtyOff.fallback){})));
    REXCVAR_SET(native_consume_indexed_buffer, true);
    REXCVAR_SET(native_consume_indexed_buffer_dirty, false);

    armShaderHarvest(true);
    run = draw(none);
    armShaderHarvest(false);
    if (kDeveloperBuild)
        requireFallback(run, IndexedBufferFallback::Diagnostics, "a shader harvest runs Original");
    else
        requireConsumed(run, false, false, "with no recorder a clean root is consumed");

#if REREVVED_DEVELOPER
    const auto scratch = [](const char* name)
    {
        return std::filesystem::temp_directory_path() / (std::string(name) + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    };
    const auto                                    routeDirectory = scratch("rerevved-consume-route-");
    const auto                                    sceneDirectory = scratch("rerevved-consume-scene-");
    const rerevved::tests::ScopedDirectoryRemoval routeRemoval(routeDirectory);
    const rerevved::tests::ScopedDirectoryRemoval sceneRemoval(sceneDirectory);

    // Declared after the removals, so both sessions close their files before
    // the directories go.
    struct SessionEnd
    {
        ~SessionEnd()
        {
            rerevved::gpu::diagnostics::StopAndResetSceneResourceCaptureForTests();
            rerevved::gpu::diagnostics::StopAndResetRouteTraceForTests();
        }
    } sessionEnd;

    std::string error;
    UNSCOPED_INFO("start the route trace fixture");
    REQUIRE(rerevved::gpu::diagnostics::StartRouteTrace(routeDirectory, "fixture", "fixture", error));
    run = draw(none);
    requireUserPointerKeepsOriginal("a route trace runs a wrapper's Original");
    rerevved::gpu::diagnostics::StopRouteTrace();
    requireFallback(run, IndexedBufferFallback::Diagnostics, "a route trace runs Original");

    // Before its window the session gives the draw an empty token; Original must still run.
    UNSCOPED_INFO("start the scene session fixture");
    REQUIRE(rerevved::gpu::diagnostics::StartSceneResourceCapture(sceneDirectory, 2, "fixture", "fixture", error, false, 256 * 1024 * 1024, false, false, 64 * 1024 * 1024, 1000));
    run = draw(none);
    requireUserPointerKeepsOriginal("a scene session runs a wrapper's Original");
    rerevved::gpu::diagnostics::StopAndResetSceneResourceCaptureForTests();
    requireFallback(run, IndexedBufferFallback::Diagnostics, "a scene session runs Original");
#endif

#if REREVVED_DEVELOPER
    DrawEffectConfig sampling;
    sampling.interval = 1;
    sampling.perSwap  = 0;
    DrawEffectProbe probe(sampling);
    drawEffectProbe.store(&probe);
    run = draw(none);
    drawEffectProbe.store(nullptr);
    probe.Seal();
    requireFallback(run, IndexedBufferFallback::Diagnostics, "a root the effect probe samples runs Original");
    UNSCOPED_INFO("the probe sampled that root");
    REQUIRE(probe.Counts().sampled == 1);

    // An unsampled root next to an open probe is still consumed.
    DrawEffectConfig idle;
    idle.interval = 1;
    idle.limit    = 0;
    DrawEffectProbe capped(idle);
    drawEffectProbe.store(&capped);
    run = draw(none);
    drawEffectProbe.store(nullptr);
    capped.Seal();
    const auto spent = TakeIndexedBufferConsumeCounts();
    UNSCOPED_INFO("a root the probe does not sample is consumed");
    REQUIRE((run.originals == 0 && DEV_CHECK(spent.consumed == 1)));
#endif

    // Tiled roots: exactly 0x21 behind native_consume_indexed_buffer_tiled, and
    // then the tripwires read from G at entry. A root with the tripwires satisfied.
    constexpr std::uint32_t kTiledByte = 0x21000000;
    const auto              tiledRoot  = [&](auto&& adjust, std::uint32_t graphics = kGraphics)
    {
        return draw([&](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), graphics + 0x2ABC, kTiledByte);
                        // The unreadable-tripwire case puts this word outside the fixture.
                        if (graphics + 0x33B4 <= kGuestBytes)
                            store(memory.data(), graphics + 0x33B0, 0x1234);
                        adjust(memory);
                    },
                    true,
                    graphics,
                    graphics == kGraphics ? kStack : graphics - 0x1000); // a device elsewhere keeps the stack clear of its block
    };

    // The second cvar off: the record branch is any set tiling byte.
    run = tiledRoot(none);
    requireFallback(run, IndexedBufferFallback::Tiling, "a tiled root runs Original while the tiled cvar is off");

    REXCVAR_SET(native_consume_indexed_buffer_tiled, true);
    const auto tiledNumbered = dispatcher.NumberedThrough();
    // The bracket's list header, the cursor and the dirty qwords hold values a
    // consumed call must preserve apart from the five dirty qwords.
    const auto tiledConsumed = tiledRoot([](std::vector<std::uint8_t>& memory)
                                         {
                                             store(memory.data(), kGraphics + 0x00, 0x00000001);
                                             store(memory.data(), kGraphics + 0x14, 0x00000401);
                                             store(memory.data(), kGraphics + 0x30, 0x5000);
                                             store(memory.data(), kGraphics + 0x33C0, 0x00200000);
                                             store(memory.data(), kGraphics + 0x33C4, 0x00200000);
                                             store(memory.data(), kGraphics + 0x33C8, 0x00200024);
                                             store(memory.data(), kGraphics + 0x33CC, 0x0020107C);
                                         });
#if REREVVED_DEVELOPER
    const auto    tiledCounts = TakeIndexedBufferConsumeCounts();
    std::uint64_t tiledFell   = 0;
    for (const auto count : tiledCounts.fallback)
        tiledFell += count;
#endif
    UNSCOPED_INFO("a tiled root with its tripwires satisfied skips Original and counts as consumed and as consumed tiled");
    REQUIRE((tiledConsumed.originals == 0 && DEV_CHECK(tiledCounts.consumed == 1) && DEV_CHECK(tiledCounts.consumedTiled == 1) && DEV_CHECK(tiledFell == 0)));
    UNSCOPED_INFO("a consumed tiled root replays only the dirty qwords (cursor, list header, dirty words) and no register");
    REQUIRE((tiledConsumed.after == dirtyExit(tiledConsumed.before, false) && sameRegisters(tiledConsumed.ctx, entry(kCaller))));
    UNSCOPED_INFO("a consumed tiled root is still observed, numbered and recorded");
    REQUIRE((tiledConsumed.began == 1 && tiledConsumed.recorded == 1 && dispatcher.NumberedThrough() == tiledNumbered + 1));

    // An untiled consumed root is not a tiled one.
    run = draw(none);
#if REREVVED_DEVELOPER
    const auto untiledCounts = TakeIndexedBufferConsumeCounts();
#endif
    UNSCOPED_INFO("an untiled root does not count as consumed tiled");
    REQUIRE((run.originals == 0 && DEV_CHECK(untiledCounts.consumed == 1) && DEV_CHECK(untiledCounts.consumedTiled == 0)));

    // Each tripwire broken alone.
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x33B0, 0);
                    });
    requireFallback(run, IndexedBufferFallback::TiledState, "a closed bracket word G+0x33B0 runs Original");
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x31AC, 1);
                    });
    requireFallback(run, IndexedBufferFallback::TiledState, "a nonzero G+0x31AC runs Original");
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x2ABC, 0x21200000);
                    });
    requireFallback(run, IndexedBufferFallback::TiledState, "an allocation failure bit G+0x2ABD & 0x20 runs Original");
    // Other bits of the mode byte are not a tripwire.
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x2ABC, 0x21DF0000);
                    });
    UNSCOPED_INFO("mode bits other than 0x20 do not trip");
    REQUIRE(run.originals == 0);
    DEV_DO(TakeIndexedBufferConsumeCounts());

    // Only the exact byte 0x21 is a tiled root; every other set bit stays Tiling.
    for (const std::uint32_t tiling : { 0x01000000U, 0x20000000U, 0x31000000U, 0x11000000U, 0x61000000U, 0xA1000000U })
    {
        run = tiledRoot([&](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, tiling);
                        });
        requireFallback(run, IndexedBufferFallback::Tiling, "a tiling byte other than exactly 0x21 runs Original as tiling");
    }

    // Tiling byte 0x61, the tiled byte with the Z prepass bit, has its own cvar. The root's tiled branch reads only bit
    // 0x01, so it runs as 0x21 when no ring wrap or tile list growth leads to a callee that could read bit 0x40.
    constexpr std::uint32_t kPrepassByte = 0x61000000;
    const auto              prepassRoot  = [&](auto&& adjust)
    {
        return tiledRoot([&](std::vector<std::uint8_t>& memory)
                         {
                             store(memory.data(), kGraphics + 0x2ABC, kPrepassByte);
                             adjust(memory);
                         });
    };
    const auto prepassClean = [](std::vector<std::uint8_t>& memory)
    {
        for (std::uint32_t offset = 0; offset < 0x28; offset += 4)
            store(memory.data(), kGraphics + offset, 0);
        store(memory.data(), kGraphics + 0x30, 0x5000);
        store(memory.data(), kGraphics + 0x38, 0x6000);
        store(memory.data(), kGraphics + 0x33C0, 0x00200000);
        store(memory.data(), kGraphics + 0x33C4, 0x00200000);
        store(memory.data(), kGraphics + 0x33C8, 0x00200024);
        store(memory.data(), kGraphics + 0x33CC, 0x0020107C);
    };
#if REREVVED_DEVELOPER
    const bool savedCensus = REXCVAR_GET(native_original_census);
    REXCVAR_SET(native_original_census, true);
#endif
    DEV_DO(TakeCensusCounts());
    DEV_DO(ResetCensusTilingBytes());
    run = prepassRoot(prepassClean);
    requireFallback(run, IndexedBufferFallback::Tiling, "0x61 runs Original as a tiling byte while its cvar is off");
#if REREVVED_DEVELOPER
    {
        const auto counts = TakeCensusCounts();
        UNSCOPED_INFO("the census counts the refused 0x61 root once, in the slot of its byte");
        REQUIRE((censusOnce(counts, CensusEntry::IndexedBuffer, false, CensusCause::Refused) && tilingByteHeld(counts, 0x61) == 1 && tilingByteTotal(counts) == 1 && counts.tilingBytesOther == 0));
    }
#endif

    REXCVAR_SET(native_consume_indexed_buffer_tiled_prepass, true);
    // The prepass cvar needs the tiled cvar.
    REXCVAR_SET(native_consume_indexed_buffer_tiled, false);
    run = prepassRoot(prepassClean);
    requireFallback(run, IndexedBufferFallback::Tiling, "0x61 runs Original while the tiled cvar is off");
    REXCVAR_SET(native_consume_indexed_buffer_tiled, true);

    const auto prepassNumbered = dispatcher.NumberedThrough();
    DEV_DO(TakeCensusCounts());
    run = prepassRoot(prepassClean);
    requireConsumed(run, true, false, "0x61 with its cvar on and no dirty bit counts as consumed tiled", 1);
    UNSCOPED_INFO("a consumed 0x61 root replays what a consumed 0x21 root replays");
    REQUIRE((run.after == dirtyExit(run.before, false) && sameRegisters(run.ctx, entry(kCaller))));
    UNSCOPED_INFO("a consumed 0x61 root is still observed, numbered and recorded");
    REQUIRE((run.began == 1 && run.recorded == 1 && dispatcher.NumberedThrough() == prepassNumbered + 1));
#if REREVVED_DEVELOPER
    {
        const auto counts = TakeCensusCounts();
        UNSCOPED_INFO("the census counts the consumed 0x61 root once and no tiling byte");
        REQUIRE((censusOnce(counts, CensusEntry::IndexedBuffer, true, std::nullopt) && tilingByteTotal(counts) == 0));
    }
#endif
    // Exactly 0x21 is consumed with the prepass cvar on, as with it off.
    run = tiledRoot(none);
    requireConsumed(run, true, false, "0x21 is still consumed with the prepass cvar on", 0);

    // Each refusal of a 0x61 root is counted once under one reason, and the reasons sum to the tiled_prepass fallback.
    const auto requirePrepass = [](const Run& run, PrepassRefusal why, const char* message)
    {
#if REREVVED_DEVELOPER
        const auto    counts = TakeIndexedBufferConsumeCounts();
        std::uint64_t named = 0, others = 0;
        for (const auto count : counts.prepassRefused)
            named += count;
        for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
            if (i != static_cast<std::size_t>(IndexedBufferFallback::TiledPrepass))
                others += counts.fallback[i];
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 1 && run.replayWrites == 0 && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::TiledPrepass)] == 1) && DEV_CHECK(others == 0) &&
                 DEV_CHECK(named == 1) && DEV_CHECK(counts.prepassRefused[static_cast<std::size_t>(why)] == 1)));
    };
    // A dirty qword is cleared as in a consumed 0x21 root; the Original's ring words and cursor advance are not replayed.
    for (std::uint32_t offset = 0; offset < 0x28; offset += 4)
    {
        run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                          {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + offset, 0x00000001);
                          });
        requireConsumed(run, true, false, "0x61 with a dirty bit outside 0x1E0000 in any dirty qword is consumed", 1);
        UNSCOPED_INFO("a consumed dirty 0x61 root replays only the dirty qwords");
        REQUIRE(run.after == dirtyExit(run.before, false));
    }
    for (const std::uint32_t low : { 0x00020000U, 0x00100000U, 0x00020401U })
    {
        run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                          {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + 0x14, low);
                          });
        requirePrepass(run, PrepassRefusal::DirtyOff, "0x61 with a dirty bit of 0x1E0000 and the dirty cvar off runs Original as tiled_prepass");
    }
    // A cursor above the soft limit is refused whether or not a dirty qword is pending.
    run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                      {
                          prepassClean(memory);
                          store(memory.data(), kGraphics + 0x38, 0x4FFC);
                          store(memory.data(), kGraphics + 0x00, 0x00000001);
                      });
    requirePrepass(run, PrepassRefusal::Cursor, "a dirty qword with the cursor above the soft limit runs a 0x61 root's Original");
    run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                      {
                          prepassClean(memory);
                          store(memory.data(), kGraphics + 0x38, 0x5000);
                          store(memory.data(), kGraphics + 0x00, 0x00000001);
                      });
    requireConsumed(run, true, false, "a dirty qword with the cursor at the soft limit is consumed", 1);
#if REREVVED_DEVELOPER
    {
        // The census keeps the byte of a root refused for it.
        DEV_DO(TakeCensusCounts());
        DEV_DO(ResetCensusTilingBytes());
        run               = prepassRoot([&](std::vector<std::uint8_t>& memory)
                                        {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + 0x14, 0x00020000);
                                        });
        const auto counts = TakeCensusCounts();
        DEV_DO(TakeIndexedBufferConsumeCounts());
        UNSCOPED_INFO("a 0x61 root refused for its dirty word is one Original, counted in the slot of its byte");
        REQUIRE((censusOnce(counts, CensusEntry::IndexedBuffer, false, CensusCause::Refused) && tilingByteHeld(counts, 0x61) == 1 && tilingByteTotal(counts) == 1 && counts.tilingBytesOther == 0));
    }
#endif
    // With the dirty cvar on, the dirty guards decide, and bit 0x40 makes the Z prepass guard apply. The fixture names VS 0x2000
    // and PS 0x2400; the Original's extra effects of bit 0x40 (ring words, cursor, G+0x319C) are replayed by no consumed root.
    REXCVAR_SET(native_consume_indexed_buffer_dirty, true);
    {
        using Prepare = std::function<void(std::vector<std::uint8_t>&)>;
        // The shader update's objects sit clear of the device block [G, G+0x34CC) and of the ring at 0x5000.
        constexpr std::uint32_t kVs = 0x4600, kPs = 0x4A00, kDecl = 0x4C00, kPsModel = kPs + 0x100 + 0x28;
        const auto              dirtyPrepare = [&](std::uint32_t low, const Prepare& adjust)
        {
            return [=](std::vector<std::uint8_t>& memory)
            {
                prepassClean(memory);
                store(memory.data(), kGraphics + 0x3198, kVs);
                store(memory.data(), kGraphics + 0x3194, kPs);
                store(memory.data(), kGraphics + 0x2E2C, kDecl);
                store(memory.data(), kGraphics + 0x14, low);
                if (adjust)
                    adjust(memory);
            };
        };
        const Prepare modeFour = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x2954, 4);
        };
        const Prepare nullVertex = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x3198, 0);
        };

        struct Kind
        {
            std::uint32_t low;
            Prepare       adjust;
            const char*   what;
        };

        const Kind kinds[] = {
            { 0x00020000, {}, "a live VS and PS with the shader dirty bit 0x20000" },
            { 0x00100000, modeFour, "the pixel shader dirty bit with the mode already 4" },
            { 0x00080000, {}, "the stride dirty bit with a fetch hit" },
            { 0x001E0000, modeFour, "every shader dirty bit with the mode already 4" },
            { 0x00020000, nullVertex, "a null VS, where the update returns after the HIZ derive" },
        };
        for (const auto& kind : kinds)
        {
            const auto prepare = dirtyPrepare(kind.low, kind.adjust);
            auto       twin    = tiledRoot(prepare);
            requireConsumed(twin, true, true, kind.what);
            run = prepassRoot(prepare);
            requireConsumed(run, true, true, kind.what, 1);
            UNSCOPED_INFO(kind.what);
            REQUIRE((run.after == dirtyExit(run.before, false) && sameRegisters(run.ctx, entry(kCaller))));
            // Apart from its own tiling word, the host output with bit 0x40 set is the output with it clear.
            auto zeroed = run.after, other = twin.after;
            store(zeroed.data(), kGraphics + 0x2ABC, 0);
            store(other.data(), kGraphics + 0x2ABC, 0);
            UNSCOPED_INFO(kind.what);
            REQUIRE(zeroed == other);
        }
        // The Z prepass guard applies only with bit 0x40: a VS with the alternate depth-only variant is refused with it set.
        const Prepare alternate = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kVs + kIndexedBufferVertexFlagsOffset, kIndexedBufferVertexAlternate);
        };
        requireConsumed(tiledRoot(dirtyPrepare(0x00020000, alternate)), true, true, "without bit 0x40 the alternate VS is consumed as any dirty root");
        requirePrepass(prepassRoot(dirtyPrepare(0x00020000, alternate)), PrepassRefusal::DirtyZPrepass, "with bit 0x40 a VS with the alternate variant runs the Original");
        const Prepare recorded = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x2ABC, 0x61004000);
        };
        requirePrepass(prepassRoot(dirtyPrepare(0x00020000, recorded)), PrepassRefusal::DirtyRecorded, "a recorded alternate flag runs a dirty 0x61 root's Original");
        // No fold replays a toggle with bit 0x40 set.
        run = prepassRoot(dirtyPrepare(0x00100000, {}));
#if REREVVED_DEVELOPER
        {
            const auto counts = TakeIndexedBufferConsumeCounts();
            UNSCOPED_INFO("a mode fold refuses bit 0x40 and the root is a prepass refusal");
            REQUIRE((run.originals == 1 && counts.modeFoldRefused[static_cast<std::size_t>(ModeFoldGuard::ZPrepass)] == 1 && counts.fallback[static_cast<std::size_t>(IndexedBufferFallback::TiledPrepass)] == 1 &&
                     counts.prepassRefused[static_cast<std::size_t>(PrepassRefusal::DirtyMode)] == 1));
        }
#endif
        // A fetch that would patch the VS microcode: the declaration's tag differs from the record's.
        const Prepare patch = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kDecl + kIndexedBufferDeclTagOffset, 1);
        };
        requirePrepass(prepassRoot(dirtyPrepare(0x00080000, patch)), PrepassRefusal::DirtyVertexFetch, "a pending vertex fetch patch runs a dirty 0x61 root's Original");
        // The stores of 0x826ADD88 a consumed dirty root replays or refuses besides the dirty clears (G+0x2940, G+0x2ABE bit 8, the
        // shadows, the key cache and the stamp): each state runs as a plain 0x21 root and as a 0x61 root, with the same verdict.
        const auto requireStore = [](const Run& stored, bool prepass, DirtyStoreGuard guard, const char* message)
        {
#if REREVVED_DEVELOPER
            const auto    counts = TakeIndexedBufferConsumeCounts();
            const auto    total  = static_cast<std::size_t>(prepass ? IndexedBufferFallback::TiledPrepass : IndexedBufferFallback::DirtyStore);
            std::uint64_t named = 0, others = 0;
            for (const auto count : counts.dirtyStoreRefused)
                named += count;
            for (std::size_t i = 0; i < kIndexedBufferFallbackCount; ++i)
                if (i != total)
                    others += counts.fallback[i];
#endif
            UNSCOPED_INFO(message);
            REQUIRE((stored.originals == 1 && stored.replayWrites == 0 && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(counts.fallback[total] == 1) && DEV_CHECK(others == 0) && DEV_CHECK(named == 1) &&
                     DEV_CHECK(counts.dirtyStoreRefused[static_cast<std::size_t>(guard)] == 1) && DEV_CHECK(counts.prepassRefused[static_cast<std::size_t>(PrepassRefusal::DirtyStore)] == (prepass ? 1U : 0U))));
        };
        using Word       = std::pair<std::uint32_t, std::uint32_t>;
        const auto words = [](std::vector<Word> list, std::vector<Word> bytes = {}) -> Prepare
        {
            return [=](std::vector<std::uint8_t>& memory)
            {
                for (const auto& [address, value] : list)
                    store(memory.data(), address, value);
                for (const auto& [address, value] : bytes)
                    memory[address] = static_cast<std::uint8_t>(value);
            };
        };
        const auto bothRefused = [&](std::uint32_t low, const Prepare& adjust, DirtyStoreGuard guard, const char* message)
        {
            requireStore(tiledRoot(dirtyPrepare(low, adjust)), false, guard, message);
            requireStore(prepassRoot(dirtyPrepare(low, adjust)), true, guard, message);
        };
        // `modesSet` and `modesClear` are the bits of the word G+0x2ABC the guest's byte stores change; `modelled` the states
        // (kDirtyModelled*) the consumed counters must show.
        const auto bothConsumed = [&](std::uint32_t low, const Prepare& adjust, const std::vector<Word>& expect, const char* message, std::uint32_t modesSet = 0, std::uint32_t modesClear = 0, std::uint8_t modelled = 0)
        {
            for (const bool prepass : { false, true })
            {
                const auto prepare = dirtyPrepare(low, adjust);
                const auto stored  = prepass ? prepassRoot(prepare) : tiledRoot(prepare);
#if REREVVED_DEVELOPER
                const auto    counts = TakeIndexedBufferConsumeCounts();
                std::uint64_t fell   = 0;
                for (const auto count : counts.fallback)
                    fell += count;
#endif
                UNSCOPED_INFO(message);
                REQUIRE((stored.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(counts.consumedTiled == 1) && DEV_CHECK(counts.consumedDirty == 1) && DEV_CHECK(counts.consumedDirtyVertexFetch == 0) && DEV_CHECK(fell == 0) &&
                         DEV_CHECK(counts.consumedTiledPrepass == (prepass ? 1U : 0U)) && DEV_CHECK(counts.consumedHizEmit == ((modelled & kDirtyModelledHizEmit) ? 1U : 0U)) &&
                         DEV_CHECK(counts.consumedHizPending == ((modelled & kDirtyModelledHizPending) ? 1U : 0U)) && DEV_CHECK(counts.consumedSticky == ((modelled & kDirtyModelledSticky) ? 1U : 0U))));
                auto expected = dirtyExit(stored.before, false);
                for (const auto& [address, value] : expect)
                    store(expected.data(), address, value);
                store(expected.data(), kGraphics + 0x2ABC, (load(stored.before.data(), kGraphics + 0x2ABC) & ~modesClear) | modesSet);
                UNSCOPED_INFO(message);
                REQUIRE((stored.after == expected && sameRegisters(stored.ctx, entry(kCaller))));
            }
        };
        const std::vector<Word> noShaders{ { kGraphics + 0x3198, 0 }, { kGraphics + 0x3194, 0 }, { kGraphics + 0x2E4C, 0x00100000 } };
        const auto              join0 = [](std::vector<Word> a, const std::vector<Word>& b)
        {
            a.insert(a.end(), b.begin(), b.end());
            return a;
        };
        // (1) Dirty 0x20000 with no shaders: 0x826AC6C8 still derives G+0x2940, and a pending G+0x2ABD bit 4 changes with ring words.
        // 0x826AC6C8 with G+0x2ABD bit 4 set and the bound words clear: the byte is stored cleared, then two ring words (omitted).
        bothConsumed(0x00020000, words(noShaders, { { kGraphics + 0x2ABD, 0x04 } }), { { kGraphics + 0x2940, 2 } }, "dirty 0x20000 that clears G+0x2ABD bit 4 replays the byte and omits the ring words", 0, 0x00040000, kDirtyModelledHizEmit);
        bothConsumed(0x00020000, words(join0(noShaders, { { kGraphics + 0x34C0, 5 }, { kGraphics + 0x34C8, 1 } }), { { kGraphics + 0x2ABD, 0x04 } }), { { kGraphics + 0x2940, 2 } }, "G+0x34C8 == 1 clears the bit with the bound word set", 0, 0x00040000, kDirtyModelledHizEmit);
        bothConsumed(0x00020000, words(join0(noShaders, { { kGraphics + 0x34C0, 5 } }), { { kGraphics + 0x2ABD, 0x04 } }), { { kGraphics + 0x2940, 2 } }, "a set bound word and G+0x34C8 != 1 emit nothing and store nothing");
        // The emit refuses at its bounds: the cursor above the soft limit wraps first, and the words must not alias the device block.
        requireStore(tiledRoot(dirtyPrepare(0x00020000, words(join0(noShaders, { { kGraphics + 0x38, 0x4FFC } }), { { kGraphics + 0x2ABD, 0x04 } }))), false, DirtyStoreGuard::Ring, "the HIZ emit with the cursor above the soft limit runs the Original");
        requireStore(tiledRoot(dirtyPrepare(0x00020000, words(join0(noShaders, { { kGraphics + 0x30, kGraphics + 0x2900 } }), { { kGraphics + 0x2ABD, 0x04 } }))), false, DirtyStoreGuard::Extent, "the HIZ emit's ring words over the device block run the Original");
        // The omitted ring words at cursor + 4 must not land on the index object a later draw reads.
        requireStore(tiledRoot(dirtyPrepare(0x00020000, words(join0(noShaders, { { kGraphics + 0x3094, 0x5004 } }), { { kGraphics + 0x2ABD, 0x04 } }))), false, DirtyStoreGuard::Extent, "the HIZ emit's ring words over the index object run the Original");
        requireStore(prepassRoot(dirtyPrepare(0x00020000, words(join0(noShaders, { { kGraphics + 0x3094, 0x5004 } }), { { kGraphics + 0x2ABD, 0x04 } }))), true, DirtyStoreGuard::Extent, "the same for a 0x61 root");
        // A root a fold serves keeps the old refusal: the fold stores the word G+0x2ABC itself.
        requireStore(tiledRoot(dirtyPrepare(0x00020000, words({ { kGraphics + 0x3194, 0 }, { kGraphics + 0x2954, 4 }, { kGraphics + 0x2E4C, 0x00100000 } }, { { kGraphics + 0x2ABD, 0x04 } }))), false, DirtyStoreGuard::HizEmit, "a folded root with the HIZ emit runs the Original");
        bothConsumed(0x00020000, words(noShaders), { { kGraphics + 0x2940, 2 } }, "dirty 0x20000 with no shaders replays the G+0x2940 the HIZ derive stores");
        // The set arm stores the byte | 4: counted as a modelled state only when the bit was clear.
        const std::vector<Word> pending{ { kGraphics + 0x3198, 0 }, { kGraphics + 0x3194, 0 }, { kGraphics + 0x2934, 0x46 } };
        bothConsumed(0x00020000, words(pending), {}, "dirty 0x20000 that sets G+0x2ABD bit 4 replays the byte", 0x00040000, 0, kDirtyModelledHizPending);
        bothConsumed(0x00020000, words(pending, { { kGraphics + 0x2ABD, 0x04 } }), {}, "the set arm with the bit already set stores the same byte", 0x00040000, 0, 0);
        bothConsumed(0x00020000, words({ { kGraphics + 0x2940, 2 }, { kGraphics + 0x2E4C, 0x00100000 }, { kGraphics + 0x3198, 0 } }), {}, "dirty 0x20000 whose G+0x2940 already holds the derived word replays nothing");
        // (2) Dirty 0x80000 with a VS and no declaration: the shadows G+0x2920 and G+0x2924 and the stamp of variant 0 are stored.
        const auto noDeclaration = words({ { kGraphics + 0x3194, 0 }, { kGraphics + 0x2E2C, 0 }, { kGraphics + 0x2954, 5 }, { kGraphics + 0x2A9C, 7 }, { kVs + 880, 0x12345678 }, { kVs + 884, 0x0000AAAA } });
        bothConsumed(0x00080000, noDeclaration, { { kGraphics + 0x2920, 0x12345678 }, { kGraphics + 0x2924, 0x0000AAAA }, { kVs + 64, 7 } }, "dirty 0x80000 with a VS and no declaration replays the shadows and the stamp");
        // A fetch hit also stores the key cache, from the stream words.
        const auto hit = words({ { kGraphics + 0x2A9C, 7 }, { kVs + 880, 0x0A }, { kVs + 884, 0x0B }, { kPs + 0x40, 0x100 }, { kPsModel + 8, 0x100 }, { kPsModel + 0xC, 0x200 }, { kGraphics + 0x30F0, 0x11223344 }, { kGraphics + 0x30F4, 0x55667788 }, { kGraphics + 0x30F8, 0x99AABBCC }, { kGraphics + 0x30FC, 0xDDEEFF00 } });
        bothConsumed(0x00080000, hit, { { kGraphics + 0x2920, 0x0A | 0x100 }, { kGraphics + 0x2924, 0x0B | 0x200 }, { kVs + 64, 7 }, { kGraphics + 0x2E38, 0x11223344 }, { kGraphics + 0x2E3C, 0x55667788 }, { kGraphics + 0x2E40, 0x99AABBCC }, { kGraphics + 0x2E44, 0xDDEEFF00 } }, "dirty 0x80000 with a fetch hit replays the shadows, the key cache and the stamp");
        // With the PS and dirty 0x100000 (mode 4) G+0x2928 takes the pixel model word too.
        bothConsumed(0x00100000, words({ { kGraphics + 0x2954, 4 }, { kPs + 0x40, 0x100 }, { kPsModel + 0x18, 0x300 }, { kPsModel + 8, 0x100 } }), { { kGraphics + 0x2920, 0x100 }, { kGraphics + 0x2928, 0x300 } }, "dirty 0x100000 with a PS replays the pixel shadow words");
        // The stamp is stored after a ring wrap the Original makes when the cursor is above the soft limit.
        requireStore(tiledRoot(dirtyPrepare(0x00080000, words({ { kGraphics + 0x38, 0x4FFC } }))), false, DirtyStoreGuard::Ring, "a stamp after a ring wrap runs the Original");
        // (3) Dirty 0x80000 with a PS whose model word +8 would set G+0x2ABE bit 8.
        const auto sticky = words({ { kPs + 0x40, 0x100 }, { kPsModel + 8, 0x20000000 } });
        bothConsumed(0x00080000, sticky, { { kGraphics + 0x2920, 0x20000000 } }, "a PS word that sets G+0x2ABE bit 8 replays the byte", 0x800, 0, kDirtyModelledSticky);
        bothConsumed(0x00080000, words({ { kPs + 0x40, 0x100 }, { kPsModel + 8, 0x20000000 } }, { { kGraphics + 0x2ABE, 0x08 } }), { { kGraphics + 0x2920, 0x20000000 } }, "G+0x2ABE bit 8 already set stores the same byte", 0x800, 0, 0);
        bothConsumed(0x00080000, words({ { kPs + 0x40, 0x100 }, { kPsModel + 8, 0x10000000 } }), { { kGraphics + 0x2920, 0x10000000 } }, "a PS word that sets no bit stores the same byte");
        // The stores combine in the guest's order: the HIZ byte first, the PS byte later, one word.
        bothConsumed(0x000A0000, words({ { kPs + 0x40, 0x100 }, { kPsModel + 8, 0x20000000 }, { kGraphics + 0x2934, 0 }, { kGraphics + 0x2E4C, 0x00100000 } }, { { kGraphics + 0x2ABD, 0x04 } }), { { kGraphics + 0x2940, 2 }, { kGraphics + 0x2920, 0x20000000 } }, "the HIZ emit and the sticky store share one word", 0x800, 0x00040000, kDirtyModelledHizEmit | kDirtyModelledSticky);

        // (4) A VS that overlaps the device block: the guest's own cache stores could rewrite the words the guards read.
        bothRefused(0x00080000, words({ { kGraphics + 0x3198, kGraphics + 0x2E34 } }), DirtyStoreGuard::Extent, "a VS whose flag word is G+0x319C runs the Original");
        bothRefused(0x00080000, words({ { kGraphics + 0x3198, kGraphics + 0x2954 - kIndexedBufferVertexFlagsOffset } }), DirtyStoreGuard::Extent, "a VS whose flag word is the mode control word runs the Original");
        bothRefused(0x00080000, words({ { kGraphics + 0x3198, kGraphics + 0x2E38 - 0x380 } }), DirtyStoreGuard::Extent, "a VS object that reaches the key cache runs the Original");
        // Item A: the shader update's states. Stores of the guest per state: the shadows (D & 0x180000), G+0x2928 (PS, D & 0x100000),
        // the key cache (a patchable VS with a declaration, hit or miss), the stamp (every non-inline route except a miss the dirty
        // vertex fetch cvar serves, which leaves the record unstored).
        const std::vector<Word> stream{ { kGraphics + 0x30F0, 0x11223344 }, { kGraphics + 0x30F4, 0x55667788 }, { kGraphics + 0x30F8, 0x99AABBCC }, { kGraphics + 0x30FC, 0xDDEEFF00 } };
        const std::vector<Word> keyCache{ { kGraphics + 0x2E38, 0x11223344 }, { kGraphics + 0x2E3C, 0x55667788 }, { kGraphics + 0x2E40, 0x99AABBCC }, { kGraphics + 0x2E44, 0xDDEEFF00 } };
        const auto              join = [](std::vector<Word> a, const std::vector<Word>& b)
        {
            a.insert(a.end(), b.begin(), b.end());
            return a;
        };
        const std::vector<Word> noPs{ { kGraphics + 0x3194, 0 }, { kGraphics + 0x2954, 5 }, { kGraphics + 0x2A9C, 7 }, { kVs + 880, 0x12345678 }, { kVs + 884, 0x0000AAAA } };
        const std::vector<Word> withPs{ { kGraphics + 0x2A9C, 7 }, { kVs + 880, 0x0A }, { kVs + 884, 0x0B }, { kPs + 0x40, 0x100 }, { kPsModel + 8, 0x100 }, { kPsModel + 0xC, 0x200 } };
        const std::vector<Word> miss{ { kDecl + kIndexedBufferDeclTagOffset, 1 } };
        const std::vector<Word> shadowsNoPs{ { kGraphics + 0x2920, 0x12345678 }, { kGraphics + 0x2924, 0x0000AAAA } };
        const std::vector<Word> shadowsPs{ { kGraphics + 0x2920, 0x0A | 0x100 }, { kGraphics + 0x2924, 0x0B | 0x200 } };
        // PS null, declaration live, hit.
        bothConsumed(0x00080000, words(join(noPs, stream)), join(join(shadowsNoPs, keyCache), { { kVs + 64, 7 } }), "a hit with no PS replays the shadows, the key cache and the stamp");
        // PS live, declaration null.
        bothConsumed(0x00080000, words(join(withPs, { { kGraphics + 0x2E2C, 0 } })), join(shadowsPs, { { kVs + 64, 7 } }), "no declaration with a PS replays the shadows and the stamp");
        // A patchable VS with the no-patch flag 0x40 stamps without a key cache.
        bothConsumed(0x00080000, words(join(join(noPs, stream), { { kVs + 872, 0x40 } })), join(shadowsNoPs, { { kVs + 64, 7 } }), "the VS no-patch flag replays the shadows and the stamp, no key cache");
        // Pixel dirty alone: the shadows, no key cache and no stamp.
        bothConsumed(0x00100000, words(join(noPs, stream)), shadowsNoPs, "dirty 0x100000 with no PS replays the shadows only");
        // Both shader bits with the PS: G+0x2928, the key cache and the stamp.
        bothConsumed(0x00180000, words(join(join(withPs, stream), { { kGraphics + 0x2954, 4 }, { kPsModel + 0x18, 0x300 } })), join(join(shadowsPs, keyCache), { { kGraphics + 0x2928, 0x300 }, { kVs + 64, 7 } }), "dirty 0x180000 with a PS replays the shadows, G+0x2928, the key cache and the stamp");
        // Misses, which the dirty vertex fetch cvar admits: the shadows and the key cache, no stamp and no record.
        REXCVAR_SET(native_consume_dirty_vertex_fetch, true);
        const auto bothMiss = [&](const Prepare& adjust, const std::vector<Word>& expect, const char* message)
        {
            for (const bool prepass : { false, true })
            {
                const auto prepare = dirtyPrepare(0x00080000, adjust);
                const auto stored  = prepass ? prepassRoot(prepare) : tiledRoot(prepare);
#if REREVVED_DEVELOPER
                const auto counts = TakeIndexedBufferConsumeCounts();
#endif
                auto expected = dirtyExit(stored.before, false);
                for (const auto& [address, value] : expect)
                    store(expected.data(), address, value);
                UNSCOPED_INFO(message);
                REQUIRE((stored.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(counts.consumedDirtyVertexFetch == 1) && stored.after == expected && sameRegisters(stored.ctx, entry(kCaller))));
            }
        };
        bothMiss(words(join(join(noPs, stream), miss)), shadowsNoPs, "a miss with no PS replays the shadows and leaves the key cache");
        // A cached stride byte of 1, a stream byte of 2, the record tag 1 and the declaration tag 2: the cached byte stays, so a later patch still triggers.
        bothMiss(words(join(noPs, { { kVs + 40, 1 }, { kDecl + kIndexedBufferDeclTagOffset, 2 }, { kGraphics + 0x2E38, 0x01000000 }, { kGraphics + 0x30F0, 0x02000000 } })), shadowsNoPs, "a miss leaves the cached stride byte unchanged");
        bothMiss(words(join(join(withPs, stream), miss)), shadowsPs, "a miss with a PS replays the shadows and leaves the key cache");
        // An idle record (the stamp retired) is a plain miss; one still in flight makes the Original copy the VS inline.
        const std::vector<Word> idle{ { kVs + 64, 2 }, { kGraphics + 0x2A9C, 10 }, { kGraphics + 0x2A90, 0x4E00 }, { 0x4E00, 3 } };
        bothMiss(words(join(join(join(noPs, stream), miss), idle)), shadowsNoPs, "a miss whose record has retired is served");
        for (const bool prepass : { false, true })
        {
            const auto prepare = dirtyPrepare(0x00080000, words(join(join(join(join(noPs, stream), miss), idle), { { 0x4E00, 1 } })));
            requireStore(prepass ? prepassRoot(prepare) : tiledRoot(prepare), prepass, DirtyStoreGuard::InlineCopy, "a miss whose record is in flight makes the Original copy the VS inline");
        }
        REXCVAR_SET(native_consume_dirty_vertex_fetch, false);
        // KeBugCheck 245: G+0x34C0 is 0 and the VS or PS flag 0x10 is set, for any dirty bit with a live VS.
        bothRefused(0x00080000, words({ { kGraphics + 0x3194, 0 }, { kGraphics + 0x2954, 5 }, { kVs + 872, 0x10 } }), DirtyStoreGuard::BugCheck, "a VS flag 0x10 with G+0x34C0 zero reaches KeBugCheck");
        bothRefused(0x00080000, words({ { kPs + 0x28, 0x10 } }), DirtyStoreGuard::BugCheck, "a PS flag 0x10 with G+0x34C0 zero reaches KeBugCheck");
        bothRefused(0x00020000, words({ { kVs + 872, 0x10 } }), DirtyStoreGuard::BugCheck, "dirty 0x20000 with a VS flag 0x10 and G+0x34C0 zero reaches KeBugCheck");
        bothConsumed(0x00080000, words({ { kGraphics + 0x3194, 0 }, { kGraphics + 0x2954, 5 }, { kVs + 872, 0x10 }, { kGraphics + 0x34C0, 1 } }), {}, "G+0x34C0 nonzero leaves the import state alone");
        // Item B: one rule by backing key. A span of the update that shares backing with the device block, the ring window, the
        // tile record or another written object keeps the Original (the fixture's guest memory is one flat view, so a span in
        // another view is a span with no backing here; the key table itself is the ring stub tests').
        bothRefused(0x00080000, words({ { kGraphics + 0x2E2C, kGraphics - 0x30 } }), DirtyStoreGuard::Extent, "a declaration window that reaches G+0 runs the Original");
        bothRefused(0x00080000, words({ { kGraphics + 0x30, kVs + 36 }, { kGraphics + 0x34, kVs + 60 } }), DirtyStoreGuard::Extent, "a VS in the ring window runs the Original");
        bothRefused(0x00080000, words({ { kGraphics + 0x33C8, kVs + 60 }, { kGraphics + 0x33CC, kVs + 0x400 } }), DirtyStoreGuard::Extent, "a tile record at VS+64 runs the Original");
        bothRefused(0x00080000, words({ { kGraphics + 0x3194, kVs + 0x100 } }), DirtyStoreGuard::Extent, "a PS window inside the VS window runs the Original");
        bothRefused(0x00080000, words({ { kGraphics + 0x2E2C, kVs + 0x100 } }), DirtyStoreGuard::Extent, "a declaration window inside the VS window runs the Original");
        // The regions must not share backing with each other: the ring over the device block, and the tile record in the ring.
        requireStore(tiledRoot(dirtyPrepare(0x00020000, words({ { kGraphics + 0x30, kGraphics + 0x2900 }, { kGraphics + 0x34, kGraphics + 0x2980 } }))), false, DirtyStoreGuard::Extent, "a ring window over the device block runs the Original");
        bothRefused(0x00020000, words({ { kGraphics + 0x30, 0x5000 }, { kGraphics + 0x34, 0x5200 }, { kGraphics + 0x33C8, 0x5100 }, { kGraphics + 0x33CC, 0x5400 } }), DirtyStoreGuard::Extent, "a tile record in the ring window runs the Original");
        // A mode fold reads the VS model words itself; one that shares backing with the tile record runs the Original.
        requireStore(tiledRoot(dirtyPrepare(0x00020000, words({ { kGraphics + 0x3194, 0 }, { kGraphics + 0x2954, 4 }, { kVs + 0x380, 0x100 }, { kGraphics + 0x33C8, kVs + 0x46C }, { kGraphics + 0x33CC, kVs + 0x500 } }))), false, DirtyStoreGuard::Extent, "a mode fold whose VS model word is in the tile record runs the Original");
        // Item C: a store the writer rejects after the writable check is not a consumed draw, and the dirty words stay.
        {
            static std::atomic<int> faults{ 0 };
            faults = 0;
            SetFetchMissFaultHandler([]() noexcept
                                     {
                                         ++faults;
                                     });
            failWriteAt = kGraphics + 0x2940;
            DEV_DO(TakeIndexedBufferConsumeCounts());
            const auto broken = tiledRoot(dirtyPrepare(0x00020000, words(noShaders)));
            failWriteAt.reset();
            SetFetchMissFaultHandler(nullptr);
#if REREVVED_DEVELOPER
            const auto counts = TakeIndexedBufferConsumeCounts();
#endif
            UNSCOPED_INFO("a rejected planned store raises the fault once, counts no consume and clears no dirty word");
            REQUIRE((faults == 1 && broken.originals == 0 && DEV_CHECK(counts.consumed == 0) && load(broken.after.data(), kGraphics + 0x14) == 0x00020000));
        }
        run = prepassRoot(dirtyPrepare(0x00020000, {}));
        requireConsumed(run, true, true, "the refusals above leave the next dirty 0x61 root consumed", 1);
        // With the prepass cvar off every dirty root keeps its HEAD behaviour: consumed with the dirty clears alone, no store
        // replayed and none refused, in each state the fixes above replay or refuse.
        REXCVAR_SET(native_consume_indexed_buffer_tiled_prepass, false);

        struct HeadCase
        {
            std::uint32_t low;
            Prepare       adjust;
            const char*   what;
        };

        const HeadCase head[] = {
            { 0x00020000, words(noShaders, { { kGraphics + 0x2ABD, 0x04 } }), "off: dirty 0x20000 with a pending G+0x2ABD bit 4" },
            { 0x00020000, words(noShaders), "off: dirty 0x20000 with no shaders" },
            { 0x00020000, words({ { kGraphics + 0x3198, 0 }, { kGraphics + 0x3194, 0 }, { kGraphics + 0x2934, 0x46 } }), "off: dirty 0x20000 that would set G+0x2ABD bit 4" },
            { 0x00080000, noDeclaration, "off: dirty 0x80000 with a VS and no declaration" },
            { 0x00080000, hit, "off: dirty 0x80000 with a fetch hit" },
            { 0x00080000, words({ { kGraphics + 0x38, 0x4FFC } }), "off: dirty 0x80000 with the cursor above the soft limit" },
            { 0x00080000, sticky, "off: a PS word that would set G+0x2ABE bit 8" },
            { 0x00080000, words({ { kGraphics + 0x3198, kGraphics + 0x2E34 } }), "off: a VS whose flag word is G+0x319C" },
            { 0x00080000, words({ { kGraphics + 0x3198, kGraphics + 0x2E38 - 0x380 } }), "off: a VS object that reaches the key cache" },
            { 0x00080000, words({ { kGraphics + 0x3194, 0 }, { kGraphics + 0x2954, 5 }, { kVs + 872, 0x10 } }), "off: a VS flag 0x10 with G+0x34C0 zero" },
            { 0x00080000, words({ { kGraphics + 0x2E2C, kGraphics - 0x30 } }), "off: a declaration window that reaches G+0" },
            { 0x00080000, words({ { kGraphics + 0x30, kVs + 36 }, { kGraphics + 0x34, kVs + 60 } }), "off: a VS in the ring window" },
            { 0x00080000, words({ { kGraphics + 0x33C8, kVs + 60 }, { kGraphics + 0x33CC, kVs + 0x400 } }), "off: a tile record at VS+64" },
        };
        for (const auto& state : head)
        {
            const auto stored = tiledRoot(dirtyPrepare(state.low, state.adjust));
            requireConsumed(stored, true, true, state.what, 0);
            UNSCOPED_INFO(state.what);
            REQUIRE((stored.after == dirtyExit(stored.before, false) && sameRegisters(stored.ctx, entry(kCaller))));
            // A dirty 0x61 root keeps HEAD's tiling refusal, in every one of these states.
            requireFallback(prepassRoot(dirtyPrepare(state.low, state.adjust)), IndexedBufferFallback::Tiling, state.what);
        }
        REXCVAR_SET(native_consume_indexed_buffer_tiled_prepass, true);
    }
    REXCVAR_SET(native_consume_indexed_buffer_dirty, false);
    // Roots whose Original would wrap the ring or grow the tile list reach callees with indirect targets, so they keep it.
    run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                      {
                          prepassClean(memory);
                          store(memory.data(), kGraphics + 0x38, 0x4FFC);
                      });
    requirePrepass(run, PrepassRefusal::Cursor, "a cursor above the soft limit runs a 0x61 root's Original");
    run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                      {
                          prepassClean(memory);
                          store(memory.data(), kGraphics + 0x38, 0x5000);
                      });
    requireConsumed(run, true, false, "a cursor at the soft limit does not wrap");
    run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                      {
                          prepassClean(memory);
                          store(memory.data(), kGraphics + 0x33C8, 0x00201070);
                      });
    requirePrepass(run, PrepassRefusal::TileRecord, "a tile list record that does not fit runs a 0x61 root's Original");
    run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                      {
                          prepassClean(memory);
                          store(memory.data(), kGraphics + 0x33C8, 0x0020106C);
                      });
    requireConsumed(run, true, false, "a tile list record that fits exactly needs no growth");
    // A call of more than 65535 indices loops, and the later passes are not tested at entry.
    for (const std::uint32_t count : { 0xFFFFU, 0x10000U })
    {
        run = draw([&](std::vector<std::uint8_t>& memory)
                   {
                       store(memory.data(), kGraphics + 0x2ABC, kPrepassByte);
                       store(memory.data(), kGraphics + 0x33B0, 0x1234);
                       prepassClean(memory);
                   },
                   true,
                   kGraphics,
                   kStack,
                   count);
        if (count == 0xFFFF)
            requireConsumed(run, true, false, "a call of 65535 indices makes one pass");
        else
            requirePrepass(run, PrepassRefusal::IndexCount, "a call that loops runs a 0x61 root's Original");
    }
#if REREVVED_DEVELOPER
    {
        // A sampled 0x61 root that loops is still a prepass refusal, ahead of the diagnostics.
        DrawEffectProbe loopProbe(sampling);
        drawEffectProbe.store(&loopProbe);
        run = draw([&](std::vector<std::uint8_t>& memory)
                   {
                       store(memory.data(), kGraphics + 0x2ABC, kPrepassByte);
                       store(memory.data(), kGraphics + 0x33B0, 0x1234);
                       prepassClean(memory);
                   },
                   true,
                   kGraphics,
                   kStack,
                   0x10000);
        drawEffectProbe.store(nullptr);
        loopProbe.Seal();
        requirePrepass(run, PrepassRefusal::IndexCount, "a sampled 0x61 root that loops is a prepass refusal, not diagnostics");
    }
#endif
    // Guest state that aliases the device block: the Original's stack saves, ring stores and tile record would write
    // the words the entry tests read, and the pointer at G+0x3094 would feed a ring command from the tiling word.
    {
        constexpr std::uint32_t kBlockEnd = kGraphics + 0x33D0;
        const auto              alias     = [&](PrepassRefusal why, auto&& adjust, const char* what)
        {
            const auto aliased = prepassRoot([&](std::vector<std::uint8_t>& memory)
                                             {
                                                 prepassClean(memory);
                                                 adjust(memory);
                                             });
            requirePrepass(aliased, why, what);
        };
        // The stack reach reaches the tile list words, which the stack guard's device span does not cover.
        stackLimit = kGraphics + 0x33B8;
        run        = draw([&](std::vector<std::uint8_t>& memory)
                          {
                       store(memory.data(), kGraphics + 0x2ABC, kPrepassByte);
                       prepassClean(memory);
                          },
                          true,
                          kGraphics,
                          kGraphics + 0x3498);
        stackLimit.reset();
        requirePrepass(run, PrepassRefusal::StackReach, "a stack reach over the tile list words runs a 0x61 root's Original");
        // The ring stores at cursor + 4 and + 8.
        alias(PrepassRefusal::AliasRing, [&](std::vector<std::uint8_t>& memory)
              {
                  store(memory.data(), kGraphics + 0x30, kGraphics + 0x33C4);
              },
              "a ring cursor whose stores reach the tile cursor and end runs a 0x61 root's Original");
        run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                          {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + 0x30, kBlockEnd - 4);
                          });
        requireConsumed(run, true, false, "a ring cursor whose stores start at the end of the block is outside it");
        // The 16-byte tile record at the tile cursor.
        alias(PrepassRefusal::AliasTileRecord, [&](std::vector<std::uint8_t>& memory)
              {
                  store(memory.data(), kGraphics + 0x33C8, kGraphics);
                  store(memory.data(), kGraphics + 0x33CC, kGraphics + 16);
              },
              "a tile record in the first dirty word runs a 0x61 root's Original");
        alias(PrepassRefusal::AliasTileRecord, [&](std::vector<std::uint8_t>& memory)
              {
                  store(memory.data(), kGraphics + 0x33C8, kBlockEnd - 4);
                  store(memory.data(), kGraphics + 0x33CC, kBlockEnd + 12);
              },
              "a tile record that ends inside the block runs a 0x61 root's Original");
        run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                          {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + 0x33C8, kBlockEnd);
                              store(memory.data(), kGraphics + 0x33CC, kBlockEnd + 16);
                          });
        requireConsumed(run, true, false, "a tile record that starts at the end of the block is outside it");
        // The pointer whose words at +0 and +24 the root loads.
        for (const std::uint32_t pointer : { kGraphics + 0x2ABC, kGraphics + 0x2ABC - 3, kGraphics + 0x2AA4, kGraphics + 0x2AA4 - 3, kGraphics + 0x100, kGraphics })
        {
            alias(PrepassRefusal::AliasStatePointer, [&](std::vector<std::uint8_t>& memory)
                  {
                      store(memory.data(), kGraphics + 0x3094, pointer);
                  },
                  "a state pointer that reaches the device block runs a 0x61 root's Original");
        }
        run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                          {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + 0x3094, kBlockEnd);
                          });
        requireConsumed(run, true, false, "a state pointer just past the block is outside it");
        run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                          {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + 0x3094, kGraphics - 28);
                          });
        requireConsumed(run, true, false, "a state pointer whose words end at the device is outside it");
    }
    // A refusal already established is reported even when a later word is unreadable; otherwise the word is unreadable.
    {
        constexpr std::uint32_t kEdge = 0x4C50;
        ringStubsValidatedDevice.store(kEdge);

        struct EdgeCase
        {
            std::uint32_t         offset, value;
            IndexedBufferFallback expected;
        };

        // A known looping 0x61 root is a prepass refusal before any other word is read.
        run = draw([&](std::vector<std::uint8_t>& memory)
                   {
                       store(memory.data(), kEdge + 0x2ABC, kPrepassByte);
                   },
                   true,
                   kEdge,
                   kEdge - 0x1000,
                   0x10000);
        requirePrepass(run, PrepassRefusal::IndexCount, "a looping 0x61 root is a prepass refusal even when its tile list words are unreadable");

        for (const auto& edge : { EdgeCase{ 0x14, 0x00020000, IndexedBufferFallback::Unreadable }, EdgeCase{ 0x00, 0x00000001, IndexedBufferFallback::Unreadable }, EdgeCase{ 0x30, 0x00005000, IndexedBufferFallback::TiledPrepass }, EdgeCase{ 0x38, 0x00000000, IndexedBufferFallback::Unreadable } })
        {
            run = tiledRoot([&](std::vector<std::uint8_t>& memory)
                            {
                                store(memory.data(), kEdge + 0x2ABC, kPrepassByte);
                                store(memory.data(), kEdge + edge.offset, edge.value);
                            },
                            kEdge);
            requireFallback(run, edge.expected, "an established 0x61 refusal is reported before an unreadable tile list word, and a dirty word alone is not one");
        }
        ringStubsValidatedDevice.store(kGraphics);
    }
#if REREVVED_DEVELOPER
    {
        // With the census option off a refused root is still one Original, and nothing is counted.
        REXCVAR_SET(native_original_census, false);
        DEV_DO(TakeCensusCounts());
        run               = prepassRoot([&](std::vector<std::uint8_t>& memory)
                                        {
                              prepassClean(memory);
                              store(memory.data(), kGraphics + 0x14, 0x00020000);
                                        });
        const auto counts = TakeCensusCounts();
        DEV_DO(TakeIndexedBufferConsumeCounts());
        UNSCOPED_INFO("with the census option off no entry or tiling byte is counted");
        REQUIRE((run.originals == 1 && counts.enter[static_cast<std::size_t>(CensusEntry::IndexedBuffer)] == 0 && tilingByteTotal(counts) == 0));
        REXCVAR_SET(native_original_census, true);
    }
#endif
    // The tiled tripwires still apply.
    run = prepassRoot([&](std::vector<std::uint8_t>& memory)
                      {
                          prepassClean(memory);
                          store(memory.data(), kGraphics + 0x33B0, 0);
                      });
    requireFallback(run, IndexedBufferFallback::TiledState, "a tripped tripwire runs a 0x61 root's Original");
    // Every other set tiling byte is still refused with the cvar on.
    for (const std::uint32_t tiling : { 0x01000000U, 0x20000000U, 0x31000000U, 0x11000000U, 0xA1000000U, 0x41000000U, 0x69000000U, 0xE1000000U })
    {
        run = tiledRoot([&](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, tiling);
                        });
        requireFallback(run, IndexedBufferFallback::Tiling, "a tiling byte other than 0x21 and 0x61 runs Original as tiling");
    }
    REXCVAR_SET(native_consume_indexed_buffer_tiled_prepass, false);
#if REREVVED_DEVELOPER
    REXCVAR_SET(native_original_census, savedCensus);
#endif
    DEV_DO(TakeCensusCounts());

    // The dirty word is tested before the tripwires.
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, 0x00020000);
                    });
    requireFallback(run, IndexedBufferFallback::StateDirty, "a dirty bit of 0x1E0000 on a tiled root runs Original");
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, 0x00020000);
                        store(memory.data(), kGraphics + 0x33B0, 0);
                    });
    requireFallback(run, IndexedBufferFallback::StateDirty, "state_dirty is reported before a tripped tiled tripwire");

    // A dirty tiled root needs both cvars; the dirty guards come before the tripwires.
    REXCVAR_SET(native_consume_indexed_buffer_dirty, true);
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, 0x00020000);
                    });
    requireConsumed(run, true, true, "a dirty tiled root whose guards and tripwires hold counts in both subsets");
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, 0x00020000);
                        store(memory.data(), kGraphics + 0x33B0, 0);
                    });
    requireFallback(run, IndexedBufferFallback::TiledState, "a dirty tiled root still checks the tripwires");
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, 0x00100000);
                        store(memory.data(), kGraphics + 0x33B0, 0);
                    });
    requireFallback(run, IndexedBufferFallback::DirtyMode, "a failed dirty guard is reported before a tripped tripwire");
    REXCVAR_SET(native_consume_indexed_buffer_dirty, false);

    // The tripwires are tested before the diagnostics.
    armShaderHarvest(true);
    run = tiledRoot([](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x33B0, 0);
                    });
    requireFallback(run, IndexedBufferFallback::TiledState, "a tripped tripwire is reported before diagnostics");
    run = tiledRoot(none);
    armShaderHarvest(false);
    if (kDeveloperBuild)
        requireFallback(run, IndexedBufferFallback::Diagnostics, "a shader harvest runs a tiled root's Original");
    else
        requireConsumed(run, true, false, "with no recorder a tiled root is consumed");

    // A tripwire word outside readable memory is unreadable, not tripped.
    constexpr std::uint32_t kTripEdge = 0x4C50;
    ringStubsValidatedDevice.store(kTripEdge);
    run = tiledRoot(none, kTripEdge);
    requireFallback(run, IndexedBufferFallback::Unreadable, "an unreadable tripwire word runs Original");
    ringStubsValidatedDevice.store(kGraphics);

#if REREVVED_DEVELOPER
    // The probe samples a tiled root and keeps its Original; the sample is tiled.
    DrawEffectProbe tiledProbe(sampling);
    drawEffectProbe.store(&tiledProbe);
    run = tiledRoot(none);
    drawEffectProbe.store(nullptr);
    tiledProbe.Seal();
    requireFallback(run, IndexedBufferFallback::Diagnostics, "a tiled root the effect probe samples runs Original");
    UNSCOPED_INFO("the probe sampled that root as tiled");
    REQUIRE((tiledProbe.Counts().tiledSampled == 1 && tiledProbe.Counts().sampled == 0));
#endif

    // With the base cvar off the tiled cvar counts and skips nothing.
    REXCVAR_SET(native_consume_indexed_buffer, false);
    run = tiledRoot(none);
#if REREVVED_DEVELOPER
    const auto tiledOff = TakeIndexedBufferConsumeCounts();
#endif
    UNSCOPED_INFO("with the base cvar off a tiled root runs Original and nothing is counted");
    REQUIRE((run.originals == 1 && DEV_CHECK(tiledOff.consumed == 0) && DEV_CHECK(tiledOff.consumedTiled == 0) && DEV_CHECK(tiledOff.fallback == decltype(tiledOff.fallback){})));
    REXCVAR_SET(native_consume_indexed_buffer, true);
    REXCVAR_SET(native_consume_indexed_buffer_tiled, false);

    // Off, nothing is skipped or counted.
    REXCVAR_SET(native_consume_indexed_buffer, false);
    run = draw(none);
#if REREVVED_DEVELOPER
    const auto    off     = TakeIndexedBufferConsumeCounts();
    std::uint64_t counted = off.consumed;
    for (const auto count : off.fallback)
        counted += count;
#endif
    UNSCOPED_INFO("with the cvar off Original runs and nothing is counted");
    REQUIRE((run.originals == 1 && DEV_CHECK(counted == 0)));

    ringStubsActive.store(false);
    ringStubsValidatedDevice.store(0);
}

// Admitted user-pointer consume preserves observation, numbering and count.
void testConsumeUserPointer()
{
    struct Wrapper
    {
        UserPointerWrapper id;
        NativeDrawHook     hook, child;
        std::uint32_t      caller, childCaller;
    };

    const std::array<Wrapper, kUserPointerWrapperCount> wrappers{ {
        { UserPointerWrapper::IndexedUp, NativeDrawHook::IndexedUp, NativeDrawHook::IndexedUpLowerer, 0x82303E90, kIndexedUpLowererReturn },
        { UserPointerWrapper::NonindexedUp, NativeDrawHook::NonindexedUp, NativeDrawHook::NonindexedSink, 0x82304258, kNonindexedSinkReturn },
    } };
    constexpr std::uint32_t                             kEdge = 0x7F00;

    struct Tally
    {
        std::array<std::uint64_t, kNativeDrawHookCount> invocations{};
        std::uint64_t                                   nested = 0, attempted = 0, mismatched = 0;

        bool operator==(const Tally&) const = default;
    };

    std::atomic<std::uint64_t> began{ 0 }, recorded{ 0 };
    NativeDrawSubmission       last;
    auto                       config = skipConfig();
    config.write                      = writeFixture;
    config.writable                   = writableFixture;
    config.began                      = [&](const NativeDrawSubmission&)
    {
        ++began;
    };
    config.recorded = [&](const NativeDrawSubmission& submission, std::optional<NativeDrawReason>)
    {
        ++recorded;
        last = submission;
    };
    ScopedDispatcher dispatcher(std::move(config));

    const auto tally = [&]
    {
        const auto totals = dispatcher.Totals();
        return Tally{ totals.invocations, totals.nested, totals.attempted, reasonCount(totals.skipped, NativeDrawReason::NestingMismatch) };
    };

    struct Run
    {
        std::uint64_t             originals = 0, childOriginals = 0, began = 0, recorded = 0, replayWrites = 0;
        Tally                     counted;
        PPCContext                ctx{};
        std::vector<std::uint8_t> before, after;
    };

    // Wrapper roots keep readable edge room; stride and r1 determine IndexedUp
    // and NonindexedUp patch inputs.
    const auto draw = [&](const Wrapper& w, auto&& prepare, bool observed = true, std::uint32_t graphics = kGraphics, std::optional<std::uint32_t> stride = std::nullopt, std::uint32_t r1 = kStack)
    {
        Run run;
        run.after = guestMemory();
        run.after.resize(kGuestBytes + 0x10000);
        placeReservation(run.after.data());
        if (graphics != kGraphics)
            placeReservation(run.after.data(), graphics);
        placeStack(run.after.data(), r1);
        run.ctx        = entry(w.caller);
        run.ctx.r1.u64 = r1;
        run.ctx.r3.u64 = graphics;
        if (stride && w.id == UserPointerWrapper::NonindexedUp)
            run.ctx.r7.u64 = *stride;
        if (stride && w.id == UserPointerWrapper::IndexedUp)
            store(run.after.data(), r1 + 84, *stride); // 260(r1) in the wrapper's 176-byte frame
        const auto passed = w.id == UserPointerWrapper::IndexedUp ? stride.value_or(0) : run.ctx.r7.u32;
        store(run.after.data(), graphics + kIndexedBufferStrideByteOffset, ((passed >> 2) & 0xFF) << 24);
        prepare(run.after);
        run.before           = run.after;
        const auto slot      = static_cast<std::size_t>(w.id);
        const auto originals = wrapperOriginals[slot].load(), childOriginals = originalCalls.load(), seenBegan = began.load(), seenRecorded = recorded.load(), seenWrites = fixtureWrites.load();
        const auto start = tally();
        if (observed)
            install(dispatcher);
        wrapper(w.hook)(run.ctx, run.after.data());
        if (observed)
            remove();
        const auto end     = tally();
        run.originals      = wrapperOriginals[slot] - originals;
        run.childOriginals = originalCalls - childOriginals;
        run.began          = began - seenBegan;
        run.recorded       = recorded - seenRecorded;
        run.replayWrites   = fixtureWrites - seenWrites;
        for (std::size_t i = 0; i < kNativeDrawHookCount; ++i)
            run.counted.invocations[i] = end.invocations[i] - start.invocations[i];
        run.counted.nested     = end.nested - start.nested;
        run.counted.attempted  = end.attempted - start.attempted;
        run.counted.mismatched = end.mismatched - start.mismatched;
        return run;
    };
    const auto none = [](std::vector<std::uint8_t>&)
    {
    };
#if REREVVED_DEVELOPER
    const auto fellTotal = [](const UserPointerConsumeCounts& counts)
    {
        std::uint64_t total = 0;
        for (const auto& row : counts.fallback)
            for (const auto count : row)
                total += count;
        return total;
    };
#endif
    // Original and its child ran once, nothing was consumed, and `reason` is the only fallback counted.
    const auto requireFallback = [&](const Wrapper& w, const Run& run, UserPointerFallback reason, const char* message)
    {
#if REREVVED_DEVELOPER
        const auto counts = TakeUserPointerConsumeCounts();
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 1 && run.childOriginals == 1 && run.replayWrites == 0 && DEV_CHECK(counts.consumed == decltype(counts.consumed){}) && DEV_CHECK(counts.consumedTiled == 0) && DEV_CHECK(counts.consumedDirty == 0) && DEV_CHECK(counts.fallback[static_cast<std::size_t>(w.id)][static_cast<std::size_t>(reason)] == 1) && DEV_CHECK(fellTotal(counts) == 1)));
    };
    // A clean admitted gate consumes; a dirty admitted gate still needs a bounded reservation.
    const auto requireGateOutcome = [&](const Wrapper& w, const Run& run, bool tiled, bool dirty, const char* message)
    {
        if (dirty)
        {
            requireFallback(w, run, UserPointerFallback::Reservation, "an admitted dirty gate with unbounded reservation work runs Original");
            return;
        }
#if REREVVED_DEVELOPER
        const auto counts                        = TakeUserPointerConsumeCounts();
        auto       expected                      = decltype(counts.consumed){};
        expected[static_cast<std::size_t>(w.id)] = 1;
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 0 && run.childOriginals == 0 && DEV_CHECK(counts.consumed == expected) && DEV_CHECK(counts.consumedTiled == (tiled ? 1U : 0U)) && DEV_CHECK(counts.consumedDirty == (dirty ? 1U : 0U)) && DEV_CHECK(counts.consumedDirtyVertexFetch == 0) && DEV_CHECK(fellTotal(counts) == 0)));
    };
    // The vertex-fetch gate can admit, but its reservation work is unbounded.
    const auto requireFetchReservationFallback = [&](const Wrapper& w, const Run& run, const char*)
    {
        requireFallback(w, run, UserPointerFallback::Reservation, "a vertex-fetch root with an unknown reservation runs Original");
    };

    const auto baseline = [](std::vector<std::uint8_t>& memory)
    {
        store(memory.data(), kGraphics + 0x00, 0x00000001);
        store(memory.data(), kGraphics + 0x14, 0x00000401);
        store(memory.data(), kGraphics + 0x30, 0x5000);
    };
    // The tiled and dirty consumes and the IndexedBuffer entry start off, whatever their defaults.
    const DrawConsumeCvars cvars;
    REXCVAR_SET(native_consume_user_pointer, true);
    ringStubsValidatedDevice.store(kGraphics);
    ringStubsActive.store(true);
    DEV_DO(TakeUserPointerConsumeCounts());
    DEV_DO(TakeCensusCounts());

    for (const auto& w : wrappers)
    {
        const auto census = w.id == UserPointerWrapper::IndexedUp ? CensusEntry::IndexedUp : CensusEntry::NonindexedUp;
        // With the cvar off the wrapper and its child run Original and nothing is counted.
        REXCVAR_SET(native_consume_user_pointer, false);
        const auto reference = draw(w, baseline);
        REXCVAR_SET(native_consume_user_pointer, true);
        UNSCOPED_INFO("the census counts a wrapper with the cvar off as one Original");
        REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), census, false, CensusCause::Off)));
#if REREVVED_DEVELOPER
        const auto cvarOff = TakeUserPointerConsumeCounts();
#endif
        UNSCOPED_INFO("with the cvar off a wrapper runs Original and nothing is counted");
        REQUIRE((reference.originals == 1 && reference.childOriginals == 1 && DEV_CHECK(cvarOff.consumed == decltype(cvarOff.consumed){}) && DEV_CHECK(fellTotal(cvarOff) == 0)));
        UNSCOPED_INFO("Original makes one nested call that the dispatcher counts");
        REQUIRE((reference.counted.invocations[static_cast<std::size_t>(w.child)] == 1 && reference.counted.nested == 1 && reference.counted.mismatched == 0 &&
                 reference.counted.attempted == 1));

        // Only the five dirty clears and the successful reservation rearm are replayed.
        const auto numbered = dispatcher.NumberedThrough();
        EnableNativeDrawCensus(true);
        TakeNativeDrawCensus();
        const auto consumed = draw(w, baseline);
        EnableNativeDrawCensus(false);
        const auto routeCensus = TakeNativeDrawCensus();
        UNSCOPED_INFO("the census counts a consumed wrapper once");
        REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), census, true, std::nullopt)));
        requireGateOutcome(w, consumed, false, false, "an admitted wrapper skips Original and its child and counts as consumed");
        UNSCOPED_INFO("a consumed wrapper replays only the dirty qwords and no register");
        REQUIRE((consumed.after == dirtyExit(consumed.before, true) && sameRegisters(consumed.ctx, entry(w.caller))));
        UNSCOPED_INFO("a consumed wrapper is still observed, numbered and recorded");
        REQUIRE((consumed.began == 1 && consumed.recorded == 1 && dispatcher.NumberedThrough() == numbered + 1));
        UNSCOPED_INFO("a consumed wrapper counts its invocations, its nested child and no nesting mismatch as Original does");
        REQUIRE(consumed.counted == reference.counted);
        UNSCOPED_INFO("the recorded submission names the skipped child call");
        REQUIRE((last.hook == w.hook && last.nested == 1 && last.child == w.child && last.childCaller == w.childCaller && !last.nestingMismatch));
        UNSCOPED_INFO("the route census counts the skipped child as nested");
        REQUIRE((routeCensus.roots[static_cast<std::size_t>(w.hook)] == 1 && routeCensus.nested[static_cast<std::size_t>(w.child)] == 1));

        // The fallbacks, each from the consumed case with one condition broken.
        auto run = draw(w, none, false);
        requireFallback(w, run, UserPointerFallback::Dispatcher, "a wrapper without a dispatcher runs Original");
        UNSCOPED_INFO("the census counts a refused wrapper as one Original");
        REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), census, false, CensusCause::Refused)));
        UNSCOPED_INFO("no dispatcher observes it");
        REQUIRE(run.began == 0);

        // The IndexedBuffer fixture's Original calls the wrapper on a deeper frame.
        const auto slot      = static_cast<std::size_t>(w.id);
        const auto nestedRun = wrapperOriginals[slot].load();
        nestUp               = w.id == UserPointerWrapper::IndexedUp ? 1 : 2;
        {
            auto memory = guestMemory();
            auto ctx    = entry(0x8250C768);
            install(dispatcher);
            sub_826A39F8(ctx, memory.data());
            remove();
        }
        nestUp = 0;
        {
#if REREVVED_DEVELOPER
            const auto nested                                                = TakeUserPointerConsumeCounts();
            auto       one                                                   = decltype(nested.fallback){};
            one[slot][static_cast<std::size_t>(UserPointerFallback::Nested)] = 1;
#endif
            UNSCOPED_INFO("a wrapper nested in another observed draw runs Original");
            REQUIRE((DEV_CHECK(nested.consumed == decltype(nested.consumed){}) && DEV_CHECK(nested.consumedTiled == 0) && DEV_CHECK(nested.consumedDirty == 0) && DEV_CHECK(nested.fallback == one) && wrapperOriginals[slot] == nestedRun + 1));
        }

        // Unpublished services: Original and its child run and the root is not even counted as a fallback.
        ringStubsActive.store(false);
        run = draw(w, none);
        {
#if REREVVED_DEVELOPER
            const auto inert = TakeUserPointerConsumeCounts();
#endif
            UNSCOPED_INFO("unpublished ring stubs run Original and count nothing");
            REQUIRE((run.originals == 1 && run.childOriginals == 1 && DEV_CHECK(inert.consumed == decltype(inert.consumed){}) && DEV_CHECK(fellTotal(inert) == 0)));
        }
        ringStubsActive.store(true);
        ringStubsValidatedDevice.store(0);
        run = draw(w, none);
        requireFallback(w, run, UserPointerFallback::Stubs, "ring stubs that have not checked the device run Original");
        ringStubsValidatedDevice.store(kGraphics);

        // The thread's stack reach [limit, r1 + 88) against the device words and the objects the model reads,
        // tested after the stubs and before any other guest word is read. The device is copied 0x100 bytes up
        // so that its edges have room below it for the 88 bytes above r1.
        {
            constexpr std::uint32_t kMoved    = kGraphics + 0x100;
            const auto              movedRoot = [&](std::vector<std::uint8_t>& memory)
            {
                baseline(memory);
                const auto stride = load(memory.data(), kMoved + kIndexedBufferStrideByteOffset);
                std::memmove(memory.data() + kMoved, memory.data() + kGraphics, 0x3A5C);
                std::fill(memory.begin() + kGraphics, memory.begin() + kMoved, std::uint8_t{ 0 });
                store(memory.data(), kMoved + kIndexedBufferStrideByteOffset, stride);
                // The overlapping device setup wrote G+0x34CC through kMoved+0x33CC.
                // Seed the moved reservation after the copy so its pool pointer is valid.
                placeReservation(memory.data(), kMoved);
            };
            const auto slotOf = static_cast<std::size_t>(w.id);
            ringStubsValidatedDevice.store(kMoved);
            const auto consumedWith = [&](const auto& rootFn, std::uint32_t limit, std::uint32_t r1)
            {
                stackLimit    = limit;
                const auto at = draw(w, rootFn, true, kMoved, std::nullopt, r1);
                stackLimit.reset();
#if REREVVED_DEVELOPER
                const auto counts = TakeUserPointerConsumeCounts();
#endif
                if (at.originals == 0 && at.childOriginals == 0 && DEV_CHECK(counts.consumed[slotOf] == 1) && DEV_CHECK(fellTotal(counts) == 0))
                    return true;
#if REREVVED_DEVELOPER
                UNSCOPED_INFO(std::format("a refused stack runs Original with no replay stores and counts stack_overlap alone (wrapper {}, limit {:#x}, r1 {:#x}, originals {}, children {}, writes {}):{}", slotOf, limit, r1, at.originals, at.childOriginals, at.replayWrites, FormatUserPointerConsumeCounts(counts)).c_str());
#else
                UNSCOPED_INFO(std::format("a refused stack runs Original with no replay stores (wrapper {}, limit {:#x}, r1 {:#x}, originals {}, children {}, writes {})", slotOf, limit, r1, at.originals, at.childOriginals, at.replayWrites).c_str());
#endif
                REQUIRE((at.originals == 1 && at.childOriginals == 1 && at.replayWrites == 0 && DEV_CHECK(counts.consumed == decltype(counts.consumed){}) && DEV_CHECK(counts.fallback[slotOf][static_cast<std::size_t>(UserPointerFallback::StackOverlap)] == 1) && DEV_CHECK(fellTotal(counts) == 1)));
                return false;
            };
            const auto consumedAt = [&](std::uint32_t limit, std::uint32_t r1)
            {
                return consumedWith(movedRoot, limit, r1);
            };
            UNSCOPED_INFO("the wrapper footprint is 88 bytes above r1 and the device up to G+0x3A5C");
            REQUIRE((kUserPointerStackFootprints[slotOf].above == 88 && kUserPointerStackFootprints[slotOf].deviceSpan == 0x3A5C));
            const char* const wrapperName = w.id == UserPointerWrapper::IndexedUp ? "IndexedUp" : "NonindexedUp";
            requireStackEdges(wrapperName, kMoved, kUserPointerStackFootprints[slotOf].deviceSpan, kUserPointerStackFootprints[slotOf].above, consumedAt);
            UNSCOPED_INFO("the wrapper frame is the entry function's own (g188:13049, g26:13025)");
            REQUIRE(kUserPointerStackFootprints[slotOf].frame == (w.id == UserPointerWrapper::IndexedUp ? 176U : 128U));
            requireFrameEdges(wrapperName, kUserPointerStackFootprints[slotOf].frame, consumedAt);

            // The objects the device words name, moved clear of the device block (as for IndexedBuffer).
            {
                constexpr std::uint32_t kVs = 0x5000, kDecl = 0x6000;
                const auto              moved = [&](std::vector<std::uint8_t>& memory)
                {
                    movedRoot(memory);
                    store(memory.data(), kMoved + 0x3198, kVs);
                    store(memory.data(), kMoved + 0x2E2C, kDecl);
                };
                const auto movedAt = [&](std::uint32_t limit, std::uint32_t r1)
                {
                    return consumedWith(moved, limit, r1);
                };
                UNSCOPED_INFO("the moved objects of a user pointer wrapper are consumed on a clear stack");
                REQUIRE(movedAt(kStack - 0x400, kStack));
                requireObjectEdges("user pointer VS flags", kVs + 872, 4, 88, kUserPointerStackFootprints[slotOf].frame, movedAt);
                requireObjectEdges("user pointer VS record 0", kVs + 40, 24, 88, kUserPointerStackFootprints[slotOf].frame, movedAt);
                requireObjectEdges("user pointer VS record 1", kVs + 456, 24, 88, kUserPointerStackFootprints[slotOf].frame, movedAt);
                requireObjectEdges("user pointer declaration", kDecl + 32, 20, 88, kUserPointerStackFootprints[slotOf].frame, movedAt);
            }

            // The regression: the wrapper's frame stores its back chain at r1 - 176 (IndexedUp, stwu
            // g188:13049) or r1 - 128 (NonindexedUp, g26:13025). Over the dirty word G+0x14 it changes
            // a word the model reads, so the root is refused.
            const std::uint32_t frame  = w.id == UserPointerWrapper::IndexedUp ? 176 : 128;
            const std::uint32_t r1     = kMoved + 0x14 + frame;
            auto                memory = guestMemory();
            memory.resize(kGuestBytes + 0x10000);
            movedRoot(memory);
            const auto word = load(memory.data(), kMoved + 0x14);
            store(memory.data(), r1 - frame, r1);
            UNSCOPED_INFO("the wrapper's back chain store changes the dirty word");
            REQUIRE(load(memory.data(), kMoved + 0x14) != word);
            run = draw(w, movedRoot, true, kMoved, std::nullopt, r1);
            requireFallback(w, run, UserPointerFallback::StackOverlap, "a frame over G+0x14 runs Original");

            // The order: the stubs come first; the stack comes before the tiling gate.
            ringStubsValidatedDevice.store(0);
            run = draw(w, movedRoot, true, kMoved, std::nullopt, kMoved + 0x40);
            requireFallback(w, run, UserPointerFallback::Stubs, "ring stubs that have not checked the device are reported before the stack");
            ringStubsValidatedDevice.store(kMoved);
            run = draw(w, [&](std::vector<std::uint8_t>& m)
                       {
                           movedRoot(m);
                           store(m.data(), kMoved + 0x2ABC, 0x21000000);
                       },
                       true,
                       kMoved,
                       std::nullopt,
                       kMoved + 0x40);
            requireFallback(w, run, UserPointerFallback::StackOverlap, "the stack is reported before the tiling gate");
            ringStubsValidatedDevice.store(kGraphics);
        }

        for (const std::uint32_t tiling : { 0x21000000U, 0x01000000U, 0x20000000U })
        {
            run = draw(w, [&](std::vector<std::uint8_t>& memory)
                       {
                           store(memory.data(), kGraphics + 0x2ABC, tiling);
                       });
            requireFallback(w, run, UserPointerFallback::Tiling, "a set tiling byte runs Original");
        }

        ringStubsValidatedDevice.store(kEdge);
        run = draw(w, none, true, kEdge);
        requireFallback(w, run, UserPointerFallback::Unreadable, "an unreadable tiling word runs Original");
        ringStubsValidatedDevice.store(kGraphics);

        for (const std::uint32_t dirty : { 0x00020000U, 0x00100000U, 0x001E0000U, 0xFFFFFFFFU })
        {
            run = draw(w, [&](std::vector<std::uint8_t>& memory)
                       {
                           store(memory.data(), kGraphics + 0x14, dirty);
                       });
            requireFallback(w, run, UserPointerFallback::StateDirty, "a dirty bit of 0x1E0000 runs Original");
        }

        // native_consume_user_pointer_dirty: the fixture names VS 0x2000 and PS 0x2400.
        REXCVAR_SET(native_consume_user_pointer_dirty, true);
        const auto dirtyRoot = [&](std::uint32_t dirty, auto&& adjust)
        {
            return draw(w, [&](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x14, dirty);
                            adjust(memory);
                        });
        };
        const auto modeControl = [](std::uint32_t value)
        {
            return [=](std::vector<std::uint8_t>& memory)
            {
                store(memory.data(), kGraphics + 0x2954, value);
            };
        };
        const auto dirtyNumbered = dispatcher.NumberedThrough();
        const auto dirtyConsumed = dirtyRoot(0x00020000,
                                             [](std::vector<std::uint8_t>& memory)
                                             {
                                                 store(memory.data(), kGraphics + 0x00, 0x00000001);
                                                 store(memory.data(), kGraphics + 0x30, 0x5000);
                                             });
        requireGateOutcome(w, dirtyConsumed, false, true, "a dirty wrapper whose guards hold still needs a bounded reservation");
        UNSCOPED_INFO("a dirty wrapper with unbounded reservation work runs Original");
        REQUIRE(dirtyConsumed.originals == 1);
        UNSCOPED_INFO("a refused dirty wrapper is still observed, numbered and recorded with its Original child");
        REQUIRE((dirtyConsumed.began == 1 && dirtyConsumed.recorded == 1 && dirtyConsumed.counted == reference.counted && dispatcher.NumberedThrough() == dirtyNumbered + 1));

        run = dirtyRoot(0x00100000, modeControl(0));
        requireFallback(w, run, UserPointerFallback::DirtyMode, "a PS root whose Original would store mode 4 runs Original");
        run = dirtyRoot(0x00100000, modeControl(0xFFFFFFFC));
        requireGateOutcome(w, run, false, true, "a PS root already in mode 4 passes the dirty guard");
        run = dirtyRoot(0x00020000,
                        [](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x3194, 0);
                            store(memory.data(), kGraphics + 0x2954, 4);
                        });
        requireFallback(w, run, UserPointerFallback::DirtyMode, "a root without a PS whose Original would store mode 5 runs Original");
        run = dirtyRoot(0x001E0000,
                        [](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x3198, 0);
                            store(memory.data(), kGraphics + 0x2954, 0);
                        });
        requireGateOutcome(w, run, false, true, "a dirty root without a VS passes the dirty guard");

        run = dirtyRoot(0x00100000,
                        [](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, 0x00004000);
                        });
        requireFallback(w, run, UserPointerFallback::DirtyRecorded, "a dirty root with G+0x2ABE bit 0x40 runs Original");

        const auto zprepass = [](std::uint32_t flags, std::uint32_t mode)
        {
            return [=](std::vector<std::uint8_t>& memory)
            {
                store(memory.data(), kGraphics + 0x2ABC, 0x40000000);
                store(memory.data(), kGraphics + 0x2954, mode);
                store(memory.data(), 0x2000 + 872, flags);
            };
        };
        run = dirtyRoot(0x00020000, zprepass(0x20, 0));
        requireFallback(w, run, UserPointerFallback::DirtyZPrepass, "a dirty Z-prepass root with the alternate depth-only VS runs Original");
        run = dirtyRoot(0x00020000, zprepass(0xFFFFFFDF, 0));
        requireGateOutcome(w, run, false, true, "a dirty Z-prepass root without the alternate VS passes the dirty guard");
        run = dirtyRoot(0x00020000,
                        [](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, 0x40000000);
                            store(memory.data(), kGraphics + 0x3198, 0x7FF0);
                        });
        requireFallback(w, run, UserPointerFallback::Unreadable, "an unreadable VS header word runs Original");
        // A device whose mode word is readable and whose shader words are not.
        constexpr std::uint32_t kShaderEdge = 0x5000;
        ringStubsValidatedDevice.store(kShaderEdge);
        run = draw(w, [&](std::vector<std::uint8_t>& memory)
                   {
                       store(memory.data(), kShaderEdge + 0x14, 0x00020000);
                   },
                   true,
                   kShaderEdge,
                   std::nullopt,
                   kShaderEdge - 0x1000); // the fixture stack at 0x7000 lies in this device's block
        requireFallback(w, run, UserPointerFallback::Unreadable, "an unreadable VS word runs Original");
        ringStubsValidatedDevice.store(kGraphics);

        // The diagnostics come after the dirty guards.
        armShaderHarvest(true);
        run = dirtyRoot(0x00100000, modeControl(0));
        requireFallback(w, run, UserPointerFallback::DirtyMode, "a failed dirty guard is reported before diagnostics");
        run = dirtyRoot(0x00020000, none);
        armShaderHarvest(false);
        if (kDeveloperBuild)
            requireFallback(w, run, UserPointerFallback::Diagnostics, "a shader harvest runs a dirty wrapper's Original");
        else
            requireGateOutcome(w, run, false, true, "with no recorder a dirty wrapper is judged by its reservation");

        // The nested lowerer or sink sets dirty bit 0x80000 itself when the stride
        // byte differs from G+0x2E38 and a VS is set, then runs 0x826ADD88. The
        // fixture names a VS; the stride below has the byte 0x8D.
        constexpr std::uint32_t kStride      = 0x1234;
        const auto              recordedByte = [](std::uint32_t byte)
        {
            return [=](std::vector<std::uint8_t>& memory)
            {
                store(memory.data(), kGraphics + 0x2E38, byte << 24);
            };
        };
        const auto strideRoot = [&](auto&& adjust, std::uint32_t graphics = kGraphics, std::uint32_t r1 = kStack)
        {
            return draw(w, adjust, true, graphics, kStride, r1);
        };
        // No PS with mode 4: a toggle to mode 5 if 0x826ADD88 runs.
        const auto noPixelShader = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x3194, 0);
            store(memory.data(), kGraphics + 0x2954, 4);
        };
        const auto noVertexShader = [](std::vector<std::uint8_t>& memory)
        {
            store(memory.data(), kGraphics + 0x3198, 0);
        };

        run = strideRoot(none);
        requireGateOutcome(w, run, false, false, "a root whose stride byte equals G+0x2E38 stays clean and is consumed");
        UNSCOPED_INFO("a consumed stride-clean root replays only the dirty qwords");
        REQUIRE(run.after == dirtyExit(run.before, true));
        run = strideRoot(noPixelShader);
        requireGateOutcome(w, run, false, false, "an equal stride byte on a mode 4 root without a PS stays clean");
        REXCVAR_SET(native_consume_user_pointer_dirty, false);
        run = strideRoot(recordedByte(0x8E));
        requireFallback(w, run, UserPointerFallback::StateDirty, "a stride byte differing from G+0x2E38 with a VS dirties the root without the dirty cvar");
        run = strideRoot(recordedByte(0x00));
        requireFallback(w, run, UserPointerFallback::StateDirty, "a stride byte of 0x8D against a recorded 0 dirties the root without the dirty cvar");
        run = strideRoot([&](std::vector<std::uint8_t>& memory)
                         {
                             recordedByte(0x00)(memory);
                             noVertexShader(memory);
                         });
        requireGateOutcome(w, run, false, false, "a differing stride byte without a VS leaves the root clean");
        REXCVAR_SET(native_consume_user_pointer_dirty, true);
        run = strideRoot(
            [&](std::vector<std::uint8_t>& memory)
            {
                recordedByte(0x00)(memory);
                noPixelShader(memory);
            });
        requireFallback(w, run, UserPointerFallback::DirtyMode, "a differing stride byte on a mode 4 root without a PS runs Original for the toggle");
        run = strideRoot(
            [&](std::vector<std::uint8_t>& memory)
            {
                recordedByte(0x00)(memory);
                store(memory.data(), kGraphics + 0x3194, 0);
                store(memory.data(), kGraphics + 0x2954, 5);
            });
        requireGateOutcome(w, run, false, true, "a differing stride byte whose guards hold still needs a bounded reservation");
        UNSCOPED_INFO("a stride-dirty root with unbounded reservation work runs Original");
        REQUIRE(run.originals == 1);
        run = strideRoot(
            [&](std::vector<std::uint8_t>& memory)
            {
                recordedByte(0x00)(memory);
                noVertexShader(memory);
                store(memory.data(), kGraphics + 0x2954, 4);
            });
        requireGateOutcome(w, run, false, false, "a differing stride byte without a VS is consumed clean with the dirty cvar on");

        // The stride, G+0x2E38 and the VS word must all be readable.
        if (w.id == UserPointerWrapper::IndexedUp)
        {
            run = strideRoot(none, kGraphics, 0x7FD0);
            requireFallback(w, run, UserPointerFallback::Unreadable, "an unreadable stride slot runs Original");
        }
        ringStubsValidatedDevice.store(0x5300);
        run = strideRoot(none, 0x5300, 0x4000); // the fixture stack at 0x7000 lies in this device's block
        requireFallback(w, run, UserPointerFallback::Unreadable, "an unreadable G+0x2E38 runs Original");
        ringStubsValidatedDevice.store(0x5000);
        run = strideRoot(none, 0x5000, 0x4000);
        requireFallback(w, run, UserPointerFallback::Unreadable, "an unreadable VS word runs Original with a clean dirty word");
        ringStubsValidatedDevice.store(kGraphics);

        // A root with dirty bit 0x80000 consults the VS's vertex fetch cache.
        {
            FetchHarness harness;
            harness.userPointer = true;
            harness.consumed    = [&](std::uint32_t dirty, const FetchHarness::Adjust& adjust, std::optional<std::uint32_t> stride, const char* message)
            {
                const auto root = draw(
                    w,
                    [&](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, dirty);
                        adjust(memory);
                    },
                    true,
                    kGraphics,
                    stride);
                requireGateOutcome(w, root, false, true, message);
            };
            harness.fallback = [&](std::uint32_t dirty, const FetchHarness::Adjust& adjust, std::optional<std::uint32_t> stride, UserPointerFallback reason, const char* message)
            {
                const auto root = draw(
                    w,
                    [&](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, dirty);
                        adjust(memory);
                    },
                    true,
                    kGraphics,
                    stride);
                requireFallback(w, root, reason, message);
            };
            testVertexFetchPatch(harness);

            // The fetch cvar admits the state gate; the reservation still refuses before observer notification.
            static std::atomic<unsigned> observed{ 0 };
            static std::atomic<bool>     observedStride{ true };
            observed = 0;
            SetVertexFetchConsumeObserver(+[](const VertexFetchConsume& consume) noexcept
                                          {
                                              ++observed;
                                              observedStride = observedStride && consume.stride != nullptr;
                                          });
            REXCVAR_SET(native_consume_dirty_vertex_fetch, true);
            unsigned     admittedRoots = 0;
            FetchHarness enabled;
            enabled.userPointer = true;
            enabled.consumed    = harness.consumed;
            enabled.fallback    = [&](std::uint32_t dirty, const FetchHarness::Adjust& adjust, std::optional<std::uint32_t> stride, IndexedBufferFallback reason, const char* message)
            {
                const auto root = draw(
                    w,
                    [&](std::vector<std::uint8_t>& memory)
                    {
                        store(memory.data(), kGraphics + 0x14, dirty);
                        adjust(memory);
                    },
                    true,
                    kGraphics,
                    stride);
                if (reason == IndexedBufferFallback::DirtyVertexFetch)
                {
                    requireFetchReservationFallback(w, root, message);
                    ++admittedRoots;
                }
                else
                    requireFallback(w, root, reason, message);
            };
            testVertexFetchPatch(enabled);
            REXCVAR_SET(native_consume_dirty_vertex_fetch, false);
            SetVertexFetchConsumeObserver(nullptr);
            UNSCOPED_INFO("an unknown reservation is refused before notifying the vertex-fetch consume observer");
            REQUIRE((admittedRoots >= 10 && observed == 0 && observedStride));
        }

        // With the base cvar off the dirty cvar counts and skips nothing.
        REXCVAR_SET(native_consume_user_pointer, false);
        run = dirtyRoot(0x00020000, none);
#if REREVVED_DEVELOPER
        const auto dirtyOff = TakeUserPointerConsumeCounts();
#endif
        UNSCOPED_INFO("with the base cvar off a dirty wrapper runs Original and nothing is counted");
        REQUIRE((run.originals == 1 && run.childOriginals == 1 && DEV_CHECK(dirtyOff.consumed == decltype(dirtyOff.consumed){}) && DEV_CHECK(dirtyOff.consumedDirty == 0) && DEV_CHECK(fellTotal(dirtyOff) == 0)));
        REXCVAR_SET(native_consume_user_pointer, true);

        // The IndexedBuffer dirty cvar is no switch for the wrapper's dirty roots.
        REXCVAR_SET(native_consume_user_pointer_dirty, false);
        REXCVAR_SET(native_consume_indexed_buffer, true);
        REXCVAR_SET(native_consume_indexed_buffer_dirty, true);
        run = dirtyRoot(0x00020000, none);
        requireFallback(w, run, UserPointerFallback::StateDirty, "the IndexedBuffer dirty cvars do not consume a dirty wrapper");
        REXCVAR_SET(native_consume_indexed_buffer_dirty, false);
        REXCVAR_SET(native_consume_indexed_buffer, false);

        // The diagnostics.
        armShaderHarvest(true);
        run = draw(w, none);
        armShaderHarvest(false);
        if (kDeveloperBuild)
            requireFallback(w, run, UserPointerFallback::Diagnostics, "a shader harvest runs Original");
        else
            requireGateOutcome(w, run, false, false, "with no recorder a clean wrapper is consumed");

#if REREVVED_DEVELOPER
        // The label adapter capture the NonindexedUp hook began reads what Original leaves.
        claimLabelAdapter.store(true);
        run = draw(w, none);
        claimLabelAdapter.store(false);
        if (w.id == UserPointerWrapper::NonindexedUp)
            requireFallback(w, run, UserPointerFallback::Diagnostics, "a wrapper that began an adapter capture runs Original");
        else
            requireGateOutcome(w, run, false, false, "the label wrapper's adapter capture does not keep this Original");
#endif

        // Tiled roots: exactly 0x21 behind native_consume_user_pointer_tiled, and
        // then the tripwires read from G at entry.
        constexpr std::uint32_t kTiledByte = 0x21000000;
        const auto              tiledRoot  = [&](auto&& adjust, std::uint32_t graphics = kGraphics)
        {
            return draw(w, [&](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), graphics + 0x2ABC, kTiledByte);
                            // The unreadable-tripwire case puts this word outside the readable range.
                            store(memory.data(), graphics + 0x33B0, 0x1234);
                            adjust(memory);
                        },
                        true,
                        graphics,
                        std::nullopt,
                        graphics == kGraphics ? kStack : graphics - 0x1000); // a device elsewhere keeps the stack clear of its block
        };
        run = tiledRoot(none);
        requireFallback(w, run, UserPointerFallback::Tiling, "a tiled root runs Original while the tiled cvar is off");

        // The IndexedBuffer tiled cvars are no switch for the wrapper's tiled roots.
        REXCVAR_SET(native_consume_indexed_buffer, true);
        REXCVAR_SET(native_consume_indexed_buffer_tiled, true);
        run = tiledRoot(none);
        requireFallback(w, run, UserPointerFallback::Tiling, "the IndexedBuffer tiled cvars do not consume a tiled wrapper");
        REXCVAR_SET(native_consume_indexed_buffer_tiled, false);
        REXCVAR_SET(native_consume_indexed_buffer, false);

        REXCVAR_SET(native_consume_user_pointer_tiled, true);
        const auto tiledNumbered = dispatcher.NumberedThrough();
        const auto tiledConsumed = tiledRoot([](std::vector<std::uint8_t>& memory)
                                             {
                                                 store(memory.data(), kGraphics + 0x00, 0x00000001);
                                                 store(memory.data(), kGraphics + 0x14, 0x00000401);
                                                 store(memory.data(), kGraphics + 0x30, 0x5000);
                                                 store(memory.data(), kGraphics + 0x33C0, 0x00200000);
                                                 store(memory.data(), kGraphics + 0x33C4, 0x00200000);
                                                 store(memory.data(), kGraphics + 0x33C8, 0x00200024);
                                                 store(memory.data(), kGraphics + 0x33CC, 0x0020107C);
                                             });
        requireGateOutcome(w, tiledConsumed, true, false, "a tiled wrapper with its tripwires satisfied skips Original and counts as consumed tiled");
        UNSCOPED_INFO("a consumed tiled wrapper replays only the dirty qwords (cursor, list header, dirty words) and no register");
        REQUIRE((tiledConsumed.after == dirtyExit(tiledConsumed.before, true) && sameRegisters(tiledConsumed.ctx, entry(w.caller))));
        UNSCOPED_INFO("a consumed tiled wrapper is still observed, numbered and recorded with its child");
        REQUIRE((tiledConsumed.began == 1 && tiledConsumed.recorded == 1 && tiledConsumed.counted == reference.counted && dispatcher.NumberedThrough() == tiledNumbered + 1));

        // Each tripwire broken alone.
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x33B0, 0);
                        });
        requireFallback(w, run, UserPointerFallback::TiledState, "a closed bracket word G+0x33B0 runs Original");
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x31AC, 1);
                        });
        requireFallback(w, run, UserPointerFallback::TiledState, "a nonzero G+0x31AC runs Original");
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, 0x21200000);
                        });
        requireFallback(w, run, UserPointerFallback::TiledState, "an allocation failure bit G+0x2ABD & 0x20 runs Original");
        constexpr std::uint32_t kTripEdge = 0x4C50;
        ringStubsValidatedDevice.store(kTripEdge);
        run = tiledRoot(none, kTripEdge);
        requireFallback(w, run, UserPointerFallback::Unreadable, "an unreadable tripwire word runs Original");
        ringStubsValidatedDevice.store(kGraphics);

        // Only the exact byte 0x21 is a tiled root.
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x2ABC, 0x31000000);
                        });
        requireFallback(w, run, UserPointerFallback::Tiling, "a tiling byte other than exactly 0x21 runs Original as tiling");

        // The dirty word is tested before the tripwires; a dirty tiled root needs both cvars.
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x14, 0x00020000);
                            store(memory.data(), kGraphics + 0x33B0, 0);
                        });
        requireFallback(w, run, UserPointerFallback::StateDirty, "state_dirty is reported before a tripped tiled tripwire");
        REXCVAR_SET(native_consume_user_pointer_dirty, true);
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x14, 0x00020000);
                        });
        requireGateOutcome(w, run, true, true, "a dirty tiled wrapper whose guards and tripwires hold still needs a bounded reservation");
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x14, 0x00020000);
                            store(memory.data(), kGraphics + 0x33B0, 0);
                        });
        requireFallback(w, run, UserPointerFallback::TiledState, "a dirty tiled wrapper still checks the tripwires");
        REXCVAR_SET(native_consume_user_pointer_dirty, false);

        // The tripwires are tested before the diagnostics.
        armShaderHarvest(true);
        run = tiledRoot([](std::vector<std::uint8_t>& memory)
                        {
                            store(memory.data(), kGraphics + 0x33B0, 0);
                        });
        requireFallback(w, run, UserPointerFallback::TiledState, "a tripped tripwire is reported before diagnostics");
        run = tiledRoot(none);
        armShaderHarvest(false);
        if (kDeveloperBuild)
            requireFallback(w, run, UserPointerFallback::Diagnostics, "a shader harvest runs a tiled wrapper's Original");
        else
            requireGateOutcome(w, run, true, false, "with no recorder a tiled wrapper is consumed");

        // With the base cvar off the tiled cvar counts and skips nothing.
        REXCVAR_SET(native_consume_user_pointer, false);
        run = tiledRoot(none);
#if REREVVED_DEVELOPER
        const auto tiledOff = TakeUserPointerConsumeCounts();
#endif
        UNSCOPED_INFO("with the base cvar off a tiled wrapper runs Original and nothing is counted");
        REQUIRE((run.originals == 1 && run.childOriginals == 1 && DEV_CHECK(tiledOff.consumed == decltype(tiledOff.consumed){}) && DEV_CHECK(tiledOff.consumedTiled == 0) && DEV_CHECK(fellTotal(tiledOff) == 0)));
        REXCVAR_SET(native_consume_user_pointer, true);
        REXCVAR_SET(native_consume_user_pointer_tiled, false);

        // The IndexedBuffer base cvar is no switch for the wrapper.
        REXCVAR_SET(native_consume_user_pointer, false);
        REXCVAR_SET(native_consume_indexed_buffer, true);
        run = draw(w, none);
        REXCVAR_SET(native_consume_indexed_buffer, false);
#if REREVVED_DEVELOPER
        const auto indexedOnly = TakeUserPointerConsumeCounts();
#endif
        UNSCOPED_INFO("the IndexedBuffer base cvar does not consume a wrapper");
        REQUIRE((run.originals == 1 && DEV_CHECK(indexedOnly.consumed == decltype(indexedOnly.consumed){}) && DEV_CHECK(fellTotal(indexedOnly) == 0)));
        REXCVAR_SET(native_consume_user_pointer, true);

        // Taking resets the counters.
        run = draw(w, none);
#if REREVVED_DEVELOPER
        const auto first  = TakeUserPointerConsumeCounts();
        const auto second = TakeUserPointerConsumeCounts();
        UNSCOPED_INFO("taking the wrapper counters resets them");
        REQUIRE((first.consumed[slot] == 1 && second.consumed == decltype(second.consumed){} && fellTotal(second) == 0));
#endif
    }

    ringStubsActive.store(false);
    ringStubsValidatedDevice.store(0);
    REXCVAR_SET(native_consume_user_pointer, false);
}

// Unpublished services force Original; published services enable consume.
void testConsumesWaitForPublishedStubs()
{
    struct Entry
    {
        NativeDrawHook hook;
        std::uint32_t  caller;
        CensusEntry    census;
    };

    const std::array<Entry, 3> entries{ {
        { NativeDrawHook::IndexedBuffer, 0x8250C768, CensusEntry::IndexedBuffer },
        { NativeDrawHook::IndexedUp, 0x82303E90, CensusEntry::IndexedUp },
        { NativeDrawHook::NonindexedUp, 0x82304258, CensusEntry::NonindexedUp },
    } };
    const auto                 savedActive = ringStubsActive.load();
    const auto                 savedDevice = ringStubsValidatedDevice.load();
    ScopedDispatcher           dispatcher(skipConfig());
    ringStubsValidatedDevice.store(kGraphics);

    // The Original runs and the reads of one root, with the cvars and services as given.
    struct Measured
    {
        std::uint64_t originals = 0, reads = 0;
    };

    const auto measure = [&](const Entry& entry, bool cvars, bool published)
    {
        const DrawConsumeCvars scope(cvars);
        ringStubsActive.store(published);
#if REREVVED_DEVELOPER
        (void)TakeIndexedBufferConsumeCounts();
        (void)TakeUserPointerConsumeCounts();
        (void)TakeCensusCounts();
#endif
        const auto originalRuns = []
        {
            return originalCalls.load() + bufferOriginals.load() + wrapperOriginals[0].load() + wrapperOriginals[1].load();
        };
        const auto originals = originalRuns(), reads = fixtureReads.load();
        (void)run(entry.hook, entry.caller, &dispatcher);
        return Measured{ originalRuns() - originals, fixtureReads - reads };
    };
    const auto requireNoCounts = []([[maybe_unused]] const char* message)
    {
#if REREVVED_DEVELOPER
        const auto    buffer  = TakeIndexedBufferConsumeCounts();
        const auto    user    = TakeUserPointerConsumeCounts();
        std::uint64_t counted = buffer.consumed + buffer.consumedTiled + buffer.consumedDirty + user.consumedTiled + user.consumedDirty;
        for (const auto count : buffer.fallback)
            counted += count;
        for (const auto count : user.consumed)
            counted += count;
        for (const auto& row : user.fallback)
            for (const auto count : row)
                counted += count;
        UNSCOPED_INFO(message);
        REQUIRE(counted == 0);
#endif
    };
    for (const auto& entry : entries)
    {
        const auto off = measure(entry, false, false);
        requireNoCounts("with the cvars off nothing is counted");
        UNSCOPED_INFO("the census counts the cvars off as one Original");
        REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), entry.census, false, CensusCause::Off)));
        const auto unpublished = measure(entry, true, false);
        requireNoCounts("unpublished ring stubs leave the consumes uncounted");
        UNSCOPED_INFO("the census counts unpublished ring stubs as one Original");
        REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), entry.census, false, CensusCause::Off)));
        UNSCOPED_INFO("unpublished ring stubs run the same Originals as the cvars off");
        REQUIRE((off.originals > 0 && unpublished.originals == off.originals));
        UNSCOPED_INFO("unpublished ring stubs read no word for a consume");
        REQUIRE(unpublished.reads == off.reads);
        const auto published = measure(entry, true, true);
#if REREVVED_DEVELOPER
        (void)TakeIndexedBufferConsumeCounts();
        (void)TakeUserPointerConsumeCounts();
#endif
        UNSCOPED_INFO("published ring stubs make the consume read the device");
        REQUIRE(published.reads > off.reads);
        // A withdrawal that lands between the cvar test and the lease: the call runs
        // Original as if the services had never been published.
        SetRingStubLeaseProbe([]() noexcept
                              {
                                  ringStubsActive.store(false, std::memory_order_seq_cst);
                              });
        const auto withdrawn = measure(entry, true, true);
        SetRingStubLeaseProbe(nullptr);
        requireNoCounts("a withdrawal before the lease leaves the consumes uncounted");
        UNSCOPED_INFO("the census counts a lost lease as one Original");
        REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), entry.census, false, CensusCause::Lease)));
        UNSCOPED_INFO("a withdrawal before the lease reads no word for a consume");
        REQUIRE((withdrawn.originals == off.originals && withdrawn.reads == off.reads));
    }

    ringStubsActive.store(savedActive);
    ringStubsValidatedDevice.store(savedDevice);
}

// Skipping 0x826A3048 preserves allocator, staging and output for Original.
void testConsumeLowerer()
{
    constexpr std::uint32_t kRingCursor = 0x300, kSoft = 0x600, kHard = 0x680, kPool = 0x5000, kPoolBase = 0x5100, kPoolSize = 0x1D00, kProgress = 0x5800, kTileList = 0x7400;
    constexpr std::uint32_t kVertexOut = 0x7100, kIndexOut = 0x7104, kCaller = 0x82510BFC;

    struct Call
    {
        std::uint32_t vertices = 10, indices = 15, flags = 0, stride = 32, caller = kCaller, r1 = kStack;
    };

    struct Run
    {
        PPCContext                      ctx{};
        std::vector<std::uint8_t>       before, after;
        std::uint64_t                   originals = 0, recorded = 0, committed = 0;
        std::optional<NativeDrawCommit> commit;
        std::optional<NativeDrawReason> reason;
    };

    std::uint64_t                   recorded = 0, committed = 0;
    std::optional<NativeDrawCommit> lastCommit;
    std::optional<NativeDrawReason> lastReason;
    auto                            config = skipConfig();
    config.write                           = writeFixture;
    config.writable                        = writableFixture;
    config.committed                       = [&](const NativeDrawSubmission& submission)
    {
        ++committed;
        lastCommit = submission.commit;
    };
    config.recorded = [&](const NativeDrawSubmission&, std::optional<NativeDrawReason> reason)
    {
        ++recorded;
        lastReason = reason;
    };
    ScopedDispatcher dispatcher(std::move(config));
    // A dispatcher with a reader and no stores: the consume has nowhere to write.
    ScopedDispatcher readOnlyDispatcher(skipConfig());

    const auto fixedPool = [](std::vector<std::uint8_t>& memory)
    {
        store(memory.data(), kGraphics + 0x34CC, kPool);
        store(memory.data(), kPool + 152, kPoolBase);
        store(memory.data(), kPool + 156, kPoolSize);
    };
    const auto nullPool = [](std::vector<std::uint8_t>& memory)
    {
        store(memory.data(), kGraphics + 0x34CC, 0);
        store(memory.data(), kGraphics + 0x3A3C, 0x6F00); // the side buffer area end
        store(memory.data(), kGraphics + 0x3A50, 0x7F00); // the wrap limit
        store(memory.data(), kGraphics + 0x3A4C, 0x7C00); // the wrap position
        store(memory.data(), kGraphics + 0x3A48, 2);      // the segment
        store(memory.data(), kGraphics + 0x2A90, kProgress);
        store(memory.data(), kProgress + 4, 2); // the GPU is at the segment
    };
    const auto baseline = [&](std::vector<std::uint8_t>& memory)
    {
        store(memory.data(), kGraphics + 0x30, kRingCursor);
        store(memory.data(), kGraphics + 0x34, kHard);
        store(memory.data(), kGraphics + 0x38, kSoft);
        store(memory.data(), kGraphics + 0x2E38, 8U << 24); // the recorded stride byte of a 32-byte stride
        store(memory.data(), kGraphics + 0x3A58, 0x100000);
        store(memory.data(), kGraphics + 0x33C4, kTileList);
        store(memory.data(), kGraphics + 0x33C8, kTileList);
        store(memory.data(), kGraphics + 0x33CC, kTileList + 0x100);
        store(memory.data(), kStack + 84, kVertexOut);
        fixedPool(memory);
    };
    const auto drive = [&](const Call& call, auto&& prepare, NativeDrawDispatcher* installed)
    {
        Run run;
        run.after = guestMemory();
        placeStack(run.after.data(), call.r1);
        baseline(run.after);
        prepare(run.after);
        run.before           = run.after;
        run.ctx              = entry(call.caller);
        run.ctx.r1.u64       = call.r1;
        run.ctx.r6.u64       = call.vertices;
        run.ctx.r7.u64       = call.indices;
        run.ctx.r8.u64       = call.flags;
        run.ctx.r9.u64       = call.stride;
        run.ctx.r10.u64      = kIndexOut;
        const auto originals = originalCalls.load(), seenRecorded = recorded, seenCommitted = committed;
        lastCommit.reset();
        DEV_DO(TakeCensusCounts());
        if (installed)
            install(*installed);
        sub_826A3048(run.ctx, run.after.data());
        if (NativeDrawDefersToCommit(NativeDrawHook::IndexedUpLowerer, call.caller))
            commit(run.after.data(), kGraphics, call.r1);
        if (installed)
            remove();
        run.originals = originalCalls - originals;
        run.recorded  = recorded - seenRecorded;
        run.committed = committed - seenCommitted;
        run.commit    = lastCommit;
        run.reason    = lastReason;
        return run;
    };
    const auto none = [](std::vector<std::uint8_t>&)
    {
    };

    // The words a consume leaves different from Original by design: the ring words,
    // the ring cursor the commit publishes, the staged end, and the tile list.
    const auto sameButRing = [&](const Run& a, const Run& b)
    {
        for (std::uint32_t address = 0; address < a.after.size(); address += 4)
        {
            if (address >= 0x100 && address < 0x700)
                continue;
            if (address == kGraphics + 0x30 || address == kGraphics + 0x3484 || address == kGraphics + 0x33C8 || (address >= kTileList && address < kTileList + 0x100))
                continue;
            if (load(a.after.data(), address) != load(b.after.data(), address))
            {
                std::cerr << "memory differs at 0x" << std::hex << address << ": " << load(a.after.data(), address) << " vs " << load(b.after.data(), address) << std::dec << '\n';
                return false;
            }
        }
        return a.ctx.r3.u64 == b.ctx.r3.u64;
    };
#if REREVVED_DEVELOPER
    const auto fellTotal = [](const LowererConsumeCounts& counts)
    {
        std::uint64_t total = 0;
        for (const auto count : counts.fallback)
            total += count;
        return total;
    };
#endif
    // Original ran once and the entry counted off: nothing reached the verdict.
    const auto requireOff = [&](const Run& run, const char* message)
    {
#if REREVVED_DEVELOPER
        const auto counts = TakeLowererConsumeCounts();
        const auto census = TakeCensusCounts();
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 1 && DEV_CHECK(censusOnce(census, CensusEntry::Lowerer, false, CensusCause::Off)) && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(fellTotal(counts) == 0)));
    };
    // Original ran once, nothing was consumed, and `reason` is the only fallback counted.
    const auto requireFallback = [&](const Run& run, LowererFallback reason, const char* message)
    {
#if REREVVED_DEVELOPER
        const auto counts = TakeLowererConsumeCounts();
        const auto census = TakeCensusCounts();
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 1 && DEV_CHECK(censusOnce(census, CensusEntry::Lowerer, false, CensusCause::Refused)) && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(counts.fallback[static_cast<std::size_t>(reason)] == 1) && DEV_CHECK(fellTotal(counts) == 1)));
    };
    const auto requireConsumed = [&](const Run& run, const char* message)
    {
#if REREVVED_DEVELOPER
        const auto counts = TakeLowererConsumeCounts();
        const auto census = TakeCensusCounts();
#endif
#if REREVVED_DEVELOPER
        if (!(run.originals == 0 && counts.consumed == 1 && fellTotal(counts) == 0))
            std::cerr << "not consumed:" << FormatLowererConsumeCounts(counts) << " originals " << run.originals << '\n';
#endif
        UNSCOPED_INFO(message);
        REQUIRE((run.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(fellTotal(counts) == 0) && DEV_CHECK(censusOnce(census, CensusEntry::Lowerer, true, std::nullopt))));
    };

    const auto savedActive = ringStubsActive.load();
    const auto savedDevice = ringStubsValidatedDevice.load();
    exactLowerer.store(true);
    ringStubsValidatedDevice.store(kGraphics);
    ringStubsActive.store(true);
    REXCVAR_SET(native_consume_lowerer, false);
    REXCVAR_SET(native_consume_lowerer_tiled, false);
    DEV_CVAR_SET(native_lowerer_exit_check, false);
    DEV_DO(TakeLowererConsumeCounts());
    DEV_DO(TakeLowererExitCounts());
    DEV_DO(TakeCensusCounts());

    // With the cvar off the root runs Original and nothing is counted.
    const auto reference = drive({}, none, &dispatcher);
    UNSCOPED_INFO("the census counts the root with the cvar off as one Off Original");
    REQUIRE(DEV_CHECK(censusOnce(TakeCensusCounts(), CensusEntry::Lowerer, false, CensusCause::Off)));
    UNSCOPED_INFO("the reference root runs the faithful Original and commits");
    REQUIRE((reference.originals == 1 && reference.ctx.r3.u32 == 0 && reference.committed == 1 && reference.commit && reference.commit->read));
    {
#if REREVVED_DEVELOPER
        const auto counts = TakeLowererConsumeCounts();
        UNSCOPED_INFO("with the cvar off nothing is counted");
        REQUIRE((counts.consumed == 0 && fellTotal(counts) == 0));
#endif
    }
    UNSCOPED_INFO("the reference commit publishes the PM4 end");
    REQUIRE((load(reference.after.data(), kGraphics + 0x3484) == kRingCursor + 4 * 18 && load(reference.after.data(), kGraphics + 0x30) == kRingCursor + 4 * 18));

    REXCVAR_SET(native_consume_lowerer, true);
    const auto numbered = dispatcher.NumberedThrough();
    const auto consumed = drive({}, none, &dispatcher);
    requireConsumed(consumed, "an admitted root skips Original and counts as consumed");
    UNSCOPED_INFO("a consumed call returns zero");
    REQUIRE(consumed.ctx.r3.u64 == 0);
    UNSCOPED_INFO("a consumed call leaves every word but the ring's as Original does");
    REQUIRE(sameButRing(consumed, reference));
    UNSCOPED_INFO("the staged end is the entry cursor, so the commit leaves the cursor");
    REQUIRE((load(consumed.after.data(), kGraphics + 0x3484) == kRingCursor && load(consumed.after.data(), kGraphics + 0x30) == kRingCursor));
    UNSCOPED_INFO("a consumed root is still committed, numbered and recorded");
    REQUIRE((consumed.committed == 1 && consumed.recorded == 1 && dispatcher.NumberedThrough() == numbered + 1 && consumed.reason == reference.reason));
    UNSCOPED_INFO("the host reads the same buffers and counts at the commit");
    REQUIRE((consumed.commit && reference.commit && consumed.commit->read && consumed.commit->vertexDest == reference.commit->vertexDest && consumed.commit->indexDest == reference.commit->indexDest &&
             consumed.commit->vertexDwords == reference.commit->vertexDwords && consumed.commit->indexDwords == reference.commit->indexDwords &&
             consumed.commit->vertexOut == reference.commit->vertexOut && consumed.commit->indexOut == reference.commit->indexOut && consumed.commit->vertexDwords == 80 &&
             consumed.commit->indexDwords == 8 && consumed.commit->pendingEnd == kRingCursor && consumed.commit->commitEnd == kRingCursor && reference.commit->pendingEnd == kRingCursor + 72));
    UNSCOPED_INFO("the out words hold the buffers");
    REQUIRE((load(consumed.after.data(), kVertexOut) == consumed.commit->vertexDest && load(consumed.after.data(), kIndexOut) == consumed.commit->indexDest));

    // The pool shapes, sizes and flags, each against the faithful Original.
    const std::array<Call, 7>                                            calls{ { { 10, 15, 0, 32 }, { 10, 15, 4, 32 }, { 1, 1, 0, 4 }, { 0, 0, 0, 32 }, { 30, 41, 0, 32 }, { 3, 4, 4, 12 }, { 60, 2, 0, 16 } } };
    const std::array<std::function<void(std::vector<std::uint8_t>&)>, 4> pools{ {
        [](std::vector<std::uint8_t>&)
        {
        },
        [&](std::vector<std::uint8_t>& m)
        {
            store(m.data(), kGraphics + 0x3A44, kPoolBase + 0x1000 + 4);
            store(m.data(), kGraphics + 0x3A54, 1000);
        },
        [&](std::vector<std::uint8_t>& m)
        {
            nullPool(m);
        },
        [&](std::vector<std::uint8_t>& m)
        {
            // A wrap of the null pool: the position is at the end of the side buffer area, so a take with bytes wraps to segment 3 and
            // an empty one does not. The GPU word is segment 2 with the block end past the wrapped takes (g206:12440-12459).
            nullPool(m);
            store(m.data(), kGraphics + 0x3A44, 0x6F00 - 4);
            store(m.data(), kGraphics + 0x3A4C, 0x7000);
            store(m.data(), kGraphics + 0x3A50, 0x8100);
            store(m.data(), kProgress + 4, 0x8102);
        },
    } };
    for (const auto& call : calls)
    {
        for (std::size_t pool = 0; pool < pools.size(); ++pool)
        {
            const auto prepare = [&](std::vector<std::uint8_t>& memory)
            {
                store(memory.data(), kGraphics + 0x2E38, ((call.stride >> 2) & 0xFF) << 24);
                pools[pool](memory);
            };
            REXCVAR_SET(native_consume_lowerer, false);
            const auto original = drive(call, prepare, &dispatcher);
            REXCVAR_SET(native_consume_lowerer, true);
            DEV_DO(TakeLowererConsumeCounts());
            const auto skipped = drive(call, prepare, &dispatcher);
            requireConsumed(skipped, "every shape is consumed");
            UNSCOPED_INFO("the reference ran Original");
            REQUIRE(original.originals == 1);
            UNSCOPED_INFO(("a shape differs from Original: pool " + std::to_string(pool) + " vertices " + std::to_string(call.vertices)).c_str());
            REQUIRE(sameButRing(skipped, original));
        }
    }

    // A consumed draw leaves the pool where the next Original takes from.
    {
        const auto twice = [&](bool firstConsumed)
        {
            REXCVAR_SET(native_consume_lowerer, firstConsumed);
            auto first = drive({}, none, &dispatcher);
            REXCVAR_SET(native_consume_lowerer, false);
            // The second call is on the memory the first left.
            Run second;
            second.after       = first.after;
            second.ctx         = entry(kCaller);
            second.ctx.r6.u64  = 7;
            second.ctx.r7.u64  = 9;
            second.ctx.r9.u64  = 32;
            second.ctx.r10.u64 = kIndexOut;
            install(dispatcher);
            sub_826A3048(second.ctx, second.after.data());
            commit(second.after.data());
            remove();
            return second;
        };
        const auto afterOriginal = twice(false);
        const auto afterConsume  = twice(true);
        DEV_DO(TakeLowererConsumeCounts());
        UNSCOPED_INFO("a consumed draw leaves the pool, limits, staging and dirty words as Original does for the next draw");
        REQUIRE(sameButRing(afterConsume, afterOriginal));
    }

#if REREVVED_DEVELOPER
    // The exit probe against the faithful Original: no mismatch for either pool or the tiled shape.
    {
        REXCVAR_SET(native_consume_lowerer, false);
        REXCVAR_SET(native_lowerer_exit_check, true);
        TakeLowererExitCounts();
        for (std::size_t pool = 0; pool < pools.size(); ++pool)
        {
            for (const auto& call : calls)
            {
                drive(call, [&](std::vector<std::uint8_t>& memory)
                      {
                          store(memory.data(), kGraphics + 0x2E38, ((call.stride >> 2) & 0xFF) << 24);
                          pools[pool](memory);
                      },
                      &dispatcher);
            }
        }
        drive({}, [](std::vector<std::uint8_t>& memory)
              {
                  store(memory.data(), kGraphics + 0x2ABC, 0x21000000);
              },
              &dispatcher);
        auto          counts     = TakeLowererExitCounts();
        std::uint64_t mismatches = 0;
        for (const auto count : counts.mismatch)
            mismatches += count;
        UNSCOPED_INFO((std::string("the probe finds no mismatch: ") + FormatLowererExitCounts(counts)).c_str());
        REQUIRE((counts.ok == pools.size() * calls.size() + 1 && counts.tiled == 1 && counts.tiledOk == 1 && mismatches == 0 && counts.unreadable == 0));

        // A deviating Original is seen.
        lowererDeviates.store(true);
        drive({}, none, &dispatcher);
        lowererDeviates.store(false);
        counts = TakeLowererExitCounts();
        UNSCOPED_INFO("a deviating Original shows in the probe's pool_used word");
        REQUIRE((counts.ok == 0 && counts.mismatch[9] == 1));

        // The probe is only for a root under a dispatcher, and only when it is requested.
        drive({}, none, nullptr);
        drive({ .caller = kIndexedUpLowererReturn }, none, &dispatcher);
        counts = TakeLowererExitCounts();
        UNSCOPED_INFO("no dispatcher root, no probe");
        REQUIRE(counts.flushWordsCalls == 0);
        REXCVAR_SET(native_lowerer_exit_check, false);
        drive({}, none, &dispatcher);
        UNSCOPED_INFO("with the cvar off the probe does not run");
        REQUIRE(TakeLowererExitCounts().flushWordsCalls == 0);
    }
#endif

    // Fallbacks: Original runs, the one reason is counted, and nothing else changes.
    REXCVAR_SET(native_consume_lowerer, true);
    DEV_DO(TakeLowererConsumeCounts());
    {
        const auto run = drive({}, none, nullptr);
        requireFallback(run, LowererFallback::Dispatcher, "without a dispatcher the root runs Original");
    }
    {
        const auto run = drive({}, none, &readOnlyDispatcher);
        requireFallback(run, LowererFallback::Unreadable, "a dispatcher without stores cannot take the consume");
    }
    {
        ringStubsActive.store(false);
        const auto run = drive({}, none, &dispatcher);
        ringStubsActive.store(true);
        requireOff(run, "without ring stubs the root runs Original, counted off");
    }
    {
        const auto run = drive({ .caller = kIndexedUpLowererReturn }, none, &dispatcher);
        requireFallback(run, LowererFallback::Nested, "the child call of an IndexedUp wrapper is not a held root");
    }

    // The thread's stack reach [limit, r1 + 88) against the device words and the objects the model reads or
    // writes, after the stubs and before any other guest word is read. The vertex out slot is at r1+84.
    {
        const auto slotAt = [&](std::uint32_t r1)
        {
            return [r1](std::vector<std::uint8_t>& memory)
            {
                if (r1 + 84 <= kGuestBytes - 4)
                    store(memory.data(), r1 + 84, kVertexOut);
            };
        };
        const auto consumedWith = [&](const auto& prepare, std::uint32_t limit, std::uint32_t r1)
        {
            stackLimit     = limit;
            const auto run = drive({ .r1 = r1 }, [&](std::vector<std::uint8_t>& memory)
                                   {
                                       slotAt(r1)(memory);
                                       prepare(memory);
                                   },
                                   &dispatcher);
            stackLimit.reset();
#if REREVVED_DEVELOPER
            const auto counts = TakeLowererConsumeCounts();
#endif
            if (run.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(fellTotal(counts) == 0))
                return true;
            UNSCOPED_INFO("a refused stack runs Original and counts stack_overlap alone");
            REQUIRE((run.originals == 1 && DEV_CHECK(counts.consumed == 0) && DEV_CHECK(counts.fallback[static_cast<std::size_t>(LowererFallback::StackOverlap)] == 1) && DEV_CHECK(fellTotal(counts) == 1)));
            return false;
        };
        const auto consumedAt = [&](std::uint32_t limit, std::uint32_t r1)
        {
            return consumedWith(none, limit, r1);
        };
        UNSCOPED_INFO("the lowerer footprint is 88 bytes above r1 and the device up to G+0x3A5C");
        REQUIRE((kLowererStackFootprint.above == 88 && kLowererStackFootprint.deviceSpan == 0x3A5C && kLowererDeviceSpan == 0x3A5C));
        requireStackEdges("lowerer", kGraphics, kLowererDeviceSpan, kLowererStackFootprint.above, consumedAt);
        UNSCOPED_INFO("the lowerer frame is the entry function's 224 bytes (g63:13048)");
        REQUIRE(kLowererStackFootprint.frame == 224);
        requireFrameEdges("lowerer", kLowererStackFootprint.frame, consumedAt);

        // The objects the model reads or writes besides the device words: the allocator's pool object and
        // progress block, and the vertex and index out words. The pool object's reach edges, the fixed pool at
        // kPool and the null pool's progress word at kProgress + 4:
        requireObjectEdges("lowerer pool object", kPool, 160, 88, kLowererStackFootprint.frame, consumedAt);
        {
            const auto progressAt = [&](std::uint32_t limit, std::uint32_t r1)
            {
                return consumedWith(nullPool, limit, r1);
            };
            requireObjectEdges("lowerer progress word", kProgress + 4, 4, 88, kLowererStackFootprint.frame, progressAt);
        }
        // The vertex out word the slot r1+84 names and the index out word r10: the reach ends where the vertex out
        // word starts, and starts where the index out word ends (the two words are adjacent).
        {
            const auto outAt = [&](std::uint32_t limit, std::uint32_t r1)
            {
                return consumedAt(limit, r1);
            };
            constexpr std::uint32_t kFrame = 224;
            UNSCOPED_INFO("a reach ending at the vertex out word is clear");
            REQUIRE(outAt(kVertexOut - 88 - kFrame, kVertexOut - 88));
            UNSCOPED_INFO("a reach one byte into the vertex out word is refused");
            REQUIRE(!outAt(kVertexOut - 88 - kFrame, kVertexOut - 88 + 1));
            UNSCOPED_INFO("a reach starting after the index out word is clear");
            REQUIRE(outAt(kIndexOut + 4, kIndexOut + 4 + kFrame));
            UNSCOPED_INFO("a reach starting on the last byte of the index out word is refused");
            REQUIRE(!outAt(kIndexOut + 3, kIndexOut + 4 + kFrame));
        }

        // The pool object G+0x34CC names at r1 - 160 puts its base word (+152) at r1 - 8, where
        // Original's link register save lands. The root is refused.
        {
            const auto poolInFrame = [&](std::vector<std::uint8_t>& memory)
            {
                store(memory.data(), kGraphics + 0x34CC, kStack - 160);
                store(memory.data(), kStack - 160 + 152, kPoolBase);
                store(memory.data(), kStack - 160 + 156, kPoolSize);
            };
            UNSCOPED_INFO("a pool object in the frame is refused");
            REQUIRE(!consumedWith(poolInFrame, kStack - 0x400, kStack));
            UNSCOPED_INFO("the same stack with the pool object elsewhere is consumed");
            REQUIRE(consumedWith(fixedPool, kStack - 0x400, kStack));

#if REREVVED_DEVELOPER
            // The exit probe tests the same objects: a pool object in the frame is counted as stack_overlap
            // although the device words are clear, and the pool elsewhere is not.
            REXCVAR_SET(native_consume_lowerer, false);
            REXCVAR_SET(native_lowerer_exit_check, true);
            TakeLowererExitCounts();
            const auto probeWith = [&](const auto& prepare)
            {
                stackLimit = kStack - 0x400;
                drive({ .r1 = kStack }, [&](std::vector<std::uint8_t>& memory)
                      {
                          slotAt(kStack)(memory);
                          prepare(memory);
                      },
                      &dispatcher);
                stackLimit.reset();
                return TakeLowererExitCounts();
            };
            auto probed = probeWith(poolInFrame);
            UNSCOPED_INFO("the probe refuses a pool object in the frame");
            REQUIRE(probed.unmodeled[static_cast<std::size_t>(LowererExitRefusal::StackOverlap)] == 1);
            probed = probeWith(fixedPool);
            UNSCOPED_INFO("the probe accepts the pool object elsewhere");
            REQUIRE(probed.unmodeled[static_cast<std::size_t>(LowererExitRefusal::StackOverlap)] == 0);
            REXCVAR_SET(native_lowerer_exit_check, false);
            REXCVAR_SET(native_consume_lowerer, true);
#endif
        }

        // The regression: Original's entry frame stores its back chain at r1 - 224 (stwu g63:13048).
        // Over the ring cursor G+0x30 it changes a word the model reads, so the root is refused.
        constexpr std::uint32_t r1     = kGraphics + 0x30 + 224;
        auto                    memory = guestMemory();
        baseline(memory);
        const auto word = load(memory.data(), kGraphics + 0x30);
        store(memory.data(), r1 - 224, r1);
        UNSCOPED_INFO("Original's back chain store changes the ring cursor");
        REQUIRE(load(memory.data(), kGraphics + 0x30) != word);
        requireFallback(drive({ .r1 = r1 }, slotAt(r1), &dispatcher), LowererFallback::StackOverlap, "a frame over G+0x30 runs Original");

        // The order: the nesting and the stubs come first; the stack comes before the tiling gate.
        requireFallback(drive({ .caller = kIndexedUpLowererReturn, .r1 = kGraphics + 0x40 }, none, &dispatcher), LowererFallback::Nested, "a nested call is reported before the stack");
        ringStubsActive.store(false);
        requireOff(drive({ .r1 = kGraphics + 0x40 }, none, &dispatcher), "without ring stubs the stack is not reached");
        ringStubsActive.store(true);
        requireFallback(drive({ .r1 = kGraphics + 0x40 }, [](std::vector<std::uint8_t>& m)
                              {
                                  store(m.data(), kGraphics + 0x2ABC, 0x21000000);
                              },
                              &dispatcher),
                        LowererFallback::StackOverlap,
                        "the stack is reported before the tiling gate");

#if REREVVED_DEVELOPER
        // The exit probe applies the same test before it reads a guest word, and counts the call as
        // unmodeled by its own reason; a stack clear of the block is probed.
        REXCVAR_SET(native_consume_lowerer, false);
        REXCVAR_SET(native_lowerer_exit_check, true);
        TakeLowererExitCounts();
        drive({ .r1 = kGraphics + 0x40 }, slotAt(kGraphics + 0x40), &dispatcher);
        auto exits = TakeLowererExitCounts();
        UNSCOPED_INFO("the probe refuses a stack in the block");
        REQUIRE((exits.ok == 0 && exits.flushWordsCalls == 0 && exits.unmodeled[static_cast<std::size_t>(LowererExitRefusal::StackOverlap)] == 1));
        UNSCOPED_INFO("the probe counter is named stack_overlap");
        REQUIRE(FormatLowererExitCounts(exits).contains(" lowerer_exit_unmodeled_stack_overlap=1"));
        drive({ .r1 = kGraphics - 88 }, slotAt(kGraphics - 88), &dispatcher);
        exits = TakeLowererExitCounts();
        UNSCOPED_INFO("the probe runs on a stack ending exactly at G");
        REQUIRE((exits.ok == 1 && exits.unmodeled[static_cast<std::size_t>(LowererExitRefusal::StackOverlap)] == 0));
        REXCVAR_SET(native_lowerer_exit_check, false);
        REXCVAR_SET(native_consume_lowerer, true);
#endif
    }
    for (const std::uint32_t byte : { 0x01U, 0x20U, 0x21U })
    {
        const auto run = drive({}, [&](std::vector<std::uint8_t>& m)
                               {
                                   store(m.data(), kGraphics + 0x2ABC, byte << 24);
                               },
                               &dispatcher);
        requireFallback(run, LowererFallback::Tiling, "an untaken tiling byte runs Original, and 0x21 without the tiled cvar");
    }
    {
        auto run = drive({}, [](std::vector<std::uint8_t>& m)
                         {
                             store(m.data(), kGraphics + 0x14, 0x20000);
                         },
                         &dispatcher);
        requireFallback(run, LowererFallback::StateDirty, "a dirty bit that runs 0x826ADD88 runs Original");
        run = drive({ .stride = 36 }, none, &dispatcher);
        requireFallback(run, LowererFallback::StateDirty, "a stride change runs Original");
        // Without a vertex shader the stride change sets no bit.
        run = drive({ .stride = 36 }, [](std::vector<std::uint8_t>& m)
                    {
                        store(m.data(), kGraphics + 0x3198, 0);
                    },
                    &dispatcher);
        requireConsumed(run, "a stride change without a vertex shader is consumed");
    }
    {
        const auto run = drive({}, [](std::vector<std::uint8_t>& m)
                               {
                                   m[kGraphics + 0x2ABD] = 0x20;
                               },
                               &dispatcher);
        requireFallback(run, LowererFallback::AllocMarker, "the allocation failure marker runs Original");
    }
    {
        // The fixture Original has no indirect allocator, so the simple fixture stands in for it.
        exactLowerer.store(false);
        const auto run = drive({}, [](std::vector<std::uint8_t>& m)
                               {
                                   store(m.data(), kPool + 152, 0);
                               },
                               &dispatcher);
        exactLowerer.store(true);
        requireFallback(run, LowererFallback::AllocPath, "a pool without a fixed buffer runs Original");
    }
    {
        // The flush words reach the soft limit: Original may flush.
        auto run = drive({}, [](std::vector<std::uint8_t>& m)
                         {
                             store(m.data(), kGraphics + 0x1C, 1);
                             store(m.data(), kGraphics + 0x38, kRingCursor + 4 * 12 - 4);
                         },
                         &dispatcher);
        requireFallback(run, LowererFallback::RingSpace, "flush words past the soft limit run Original");
        run = drive({}, [](std::vector<std::uint8_t>& m)
                    {
                        store(m.data(), kGraphics + 0x1C, 1);
                    },
                    &dispatcher);
        requireConsumed(run, "a dirty G+0x18 below the limits is consumed");
        run = drive({}, [](std::vector<std::uint8_t>& m)
                    {
                        store(m.data(), kGraphics + 0x3A58, 100);
                    },
                    &dispatcher);
        requireFallback(run, LowererFallback::RingSpace, "a take past the pool threshold runs Original");
    }
    {
        const auto run = drive({}, [](std::vector<std::uint8_t>& m)
                               {
                                   // A pool whose top lies below the ring cursor plus 164.
                                   store(m.data(), kPool + 152, 0x200);
                                   store(m.data(), kPool + 156, 0x100);
                               },
                               &dispatcher);
        requireFallback(run, LowererFallback::AllocCapacity, "a pool too small for the takes runs Original");
    }
    {
        // The GPU is far behind the wrapped take: 0x8269B158 would wait. The fixture Original cannot wait, so the root is judged by its verdict alone.
        const auto prepare = [&](std::vector<std::uint8_t>& m)
        {
            nullPool(m);
            store(m.data(), kGraphics + 0x3A44, 0x6F00 - 100);
            store(m.data(), kProgress + 4, 0);
        };
        exactLowerer.store(false);
        const auto run = drive({}, prepare, &dispatcher);
        exactLowerer.store(true);
        requireFallback(run, LowererFallback::AllocWait, "a null pool that would wait runs Original");
    }
#if REREVVED_DEVELOPER
    {
        REXCVAR_SET(native_lowerer_exit_check, true);
        const auto run = drive({}, none, &dispatcher);
        REXCVAR_SET(native_lowerer_exit_check, false);
        TakeLowererExitCounts();
        requireFallback(run, LowererFallback::Diagnostics, "the probe needs the body");
    }
#endif

    // The tiled shape, with its tripwires.
    {
        REXCVAR_SET(native_consume_lowerer_tiled, true);
        const auto tile = [](std::vector<std::uint8_t>& m)
        {
            store(m.data(), kGraphics + 0x2ABC, 0x21000000);
            store(m.data(), kGraphics + 0x33B0, 1);
        };
        REXCVAR_SET(native_consume_lowerer, false);
        const auto tiledOriginal = drive({}, tile, &dispatcher);
        REXCVAR_SET(native_consume_lowerer, true);
        DEV_DO(TakeLowererConsumeCounts());
        const auto tiled = drive({}, tile, &dispatcher);
#if REREVVED_DEVELOPER
        const auto counts = TakeLowererConsumeCounts();
#endif
        UNSCOPED_INFO("a tiled root with its tripwires held is consumed");
        REQUIRE((tiled.originals == 0 && DEV_CHECK(counts.consumed == 1) && DEV_CHECK(counts.consumedTiled == 1) && DEV_CHECK(fellTotal(counts) == 0)));
        UNSCOPED_INFO("a consumed tiled call leaves the words Original does, but the ring and the tile record");
        REQUIRE(sameButRing(tiled, tiledOriginal));
        UNSCOPED_INFO("the tile record is skipped like the ring words");
        REQUIRE((load(tiledOriginal.after.data(), kGraphics + 0x33C8) == kTileList + 16 && load(tiled.after.data(), kGraphics + 0x33C8) == kTileList));
        UNSCOPED_INFO("the tiled call stages 27 ring words");
        REQUIRE(load(tiledOriginal.after.data(), kGraphics + 0x3484) == kRingCursor + 4 * 27);
        auto run = drive({}, [](std::vector<std::uint8_t>& m)
                         {
                             store(m.data(), kGraphics + 0x2ABC, 0x21000000);
                         },
                         &dispatcher);
        requireFallback(run, LowererFallback::TiledState, "a tiled root with the bracket clear runs Original");
        exactLowerer.store(false); // the fixture Original does not grow the tile list
        run = drive({}, [&](std::vector<std::uint8_t>& m)
                    {
                        tile(m);
                        store(m.data(), kGraphics + 0x33C8, kTileList + 0xF1);
                    },
                    &dispatcher);
        exactLowerer.store(true);
        requireFallback(run, LowererFallback::TileGrowth, "a full tile list runs Original");
        REXCVAR_SET(native_consume_lowerer_tiled, false);
    }

    // The counters format.
    {
#if REREVVED_DEVELOPER
        LowererConsumeCounts counts;
        counts.consumed                                                          = 5;
        counts.consumedTiled                                                     = 2;
        counts.fallback[static_cast<std::size_t>(LowererFallback::RingSpace)]    = 3;
        counts.fallback[static_cast<std::size_t>(LowererFallback::StackOverlap)] = 2;
        const auto line                                                          = FormatLowererConsumeCounts(counts);
        UNSCOPED_INFO(("the counters line: " + line).c_str());
        REQUIRE(line == " draw_consumed_lowerer=5 draw_consumed_lowerer_tiled=2 draw_fallback_lowerer_stack_overlap=2 draw_fallback_lowerer_ring_space=3");
#endif
    }
    REXCVAR_SET(native_consume_lowerer, false);
    exactLowerer.store(false);
    ringStubsActive.store(savedActive);
    ringStubsValidatedDevice.store(savedDevice);
}

void testConsumedChildNote()
{
    struct Seen
    {
        NativeDrawFrameCounters totals;
        NativeDrawCensus        census;
    };

    // `body` runs inside a fresh dispatcher.
    const auto observe = [](auto&& body)
    {
        ScopedDispatcher dispatcher(skipConfig());
        auto             memory = guestMemory();
        EnableNativeDrawCensus(true);
        TakeNativeDrawCensus();
        install(dispatcher);
        body(memory.data());
        remove();
        EnableNativeDrawCensus(false);
        return Seen{ dispatcher.Totals(), TakeNativeDrawCensus() };
    };
    const auto slotOf = [](NativeDrawHook hook)
    {
        return static_cast<std::size_t>(hook);
    };
    const auto mismatches = [](const Seen& seen)
    {
        return reasonCount(seen.totals.skipped, NativeDrawReason::NestingMismatch);
    };

    for (const auto [outer, child, caller] : { std::tuple{ NativeDrawHook::IndexedUp, NativeDrawHook::IndexedUpLowerer, 0x82303E90U },
                                               std::tuple{ NativeDrawHook::NonindexedUp, NativeDrawHook::NonindexedSink, 0x82304258U } })
    {
        // Noted twice, it counts the one child once.
        auto seen = observe([&, outer = outer, caller = caller](std::uint8_t* memory)
                            {
                                auto                  ctx = entry(caller);
                                const NativeDrawScope scope(outer, ctx, memory);
                                NoteNativeDrawConsumedChild(scope);
                                NoteNativeDrawConsumedChild(scope);
                            });
        UNSCOPED_INFO("a noted child counts once and is no nesting mismatch");
        REQUIRE((seen.totals.attempted == 1 && seen.totals.nested == 1 && seen.totals.invocations[slotOf(outer)] == 1 && seen.totals.invocations[slotOf(child)] == 1 &&
                 mismatches(seen) == 0 && reasonCount(seen.totals.skipped, NativeDrawReason::NoNativeRoute) == 1 && seen.census.nested[slotOf(child)] == 1));

        // A child that really ran is not counted again, noted from the root or from the child.
        seen = observe([&, outer = outer, child = child, caller = caller](std::uint8_t* memory)
                       {
                           auto                  ctx = entry(caller);
                           const NativeDrawScope scope(outer, ctx, memory);
                           {
                               auto childCtx   = entry(outer == NativeDrawHook::IndexedUp ? kIndexedUpLowererReturn : kNonindexedSinkReturn);
                               childCtx.r1.u64 = kStack - 0xB0;
                               const NativeDrawScope inner(child, childCtx, memory);
                               NoteNativeDrawConsumedChild(inner);
                           }
                           NoteNativeDrawConsumedChild(scope);
                       });
        UNSCOPED_INFO("a child that ran is not counted again");
        REQUIRE((seen.totals.attempted == 1 && seen.totals.nested == 1 && seen.totals.invocations[slotOf(child)] == 1 && mismatches(seen) == 0 &&
                 seen.census.nested[slotOf(child)] == 1));

        // A root draw overtaken by the next one at the same stack level is no longer open.
        seen = observe([&, outer = outer, caller = caller](std::uint8_t* memory)
                       {
                           auto                  ctx = entry(caller);
                           const NativeDrawScope stale(outer, ctx, memory);
                           const NativeDrawScope current(outer, ctx, memory);
                           NoteNativeDrawConsumedChild(stale);
                       });
        UNSCOPED_INFO("an abandoned root's scope notes nothing on the root that replaced it");
        REQUIRE((seen.totals.attempted == 1 && seen.totals.abandoned == 1 && seen.totals.nested == 0 && seen.totals.invocations[slotOf(child)] == 0 && mismatches(seen) == 1 &&
                 seen.census.nested[slotOf(child)] == 0));
    }

    // A root without a static child call has nothing to note.
    auto seen = observe([](std::uint8_t* memory)
                        {
                            auto                  ctx = entry(0x8250C768);
                            const NativeDrawScope scope(NativeDrawHook::IndexedBuffer, ctx, memory);
                            NoteNativeDrawConsumedChild(scope);
                        });
    UNSCOPED_INFO("an IndexedBuffer root has no child to note");
    REQUIRE((seen.totals.attempted == 1 && seen.totals.nested == 0 && seen.totals.invocations[slotOf(NativeDrawHook::IndexedBuffer)] == 1 &&
             seen.totals.invocations[slotOf(NativeDrawHook::IndexedUpLowerer)] == 0 && seen.totals.invocations[slotOf(NativeDrawHook::NonindexedSink)] == 0 &&
             mismatches(seen) == 0));

    // A root the next draw closed after the dispatcher was withdrawn is not open either.
    seen = observe([](std::uint8_t* memory)
                   {
                       auto                  ctx = entry(0x82303E90);
                       const NativeDrawScope closed(NativeDrawHook::IndexedUp, ctx, memory);
                       UNSCOPED_INFO("a withdrawal inside a draw returns false");
                       REQUIRE(!RemoveNativeDrawDispatcher(1s));
                       const NativeDrawScope next(NativeDrawHook::IndexedUp, ctx, memory);
                       UNSCOPED_INFO("no dispatcher observes the draw after the withdrawal");
                       REQUIRE(!next.Observed());
                       NoteNativeDrawConsumedChild(closed);
                       UNSCOPED_INFO("a closed root's scope is no observed wrapper");
                       REQUIRE(UserPointerConsumeVerdict(UserPointerWrapper::IndexedUp, closed, kGraphics, EntryStride{}, false) == UserPointerFallback::Dispatcher);
                   });
    UNSCOPED_INFO("a closed root's scope notes nothing");
    REQUIRE((seen.totals.attempted == 0 && seen.totals.abandoned == 1 && seen.totals.nested == 0 && seen.census.nested[slotOf(NativeDrawHook::IndexedUpLowerer)] == 0));
}

// Fixture guest memory for the tile record list header.
class ListMemory final : public IRingStubMemory
{
public:
    std::optional<std::uint32_t> Read32(std::uint32_t address) override
    {
        if (const auto found = words.find(address); found != words.end())
            return found->second;
        return std::nullopt;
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

    std::optional<std::uint32_t> Physical(std::uint32_t) override
    {
        return std::nullopt;
    }

    std::map<std::uint32_t, std::uint32_t> words;
};

// Tile-list shape follows chunk/cursor words; EndTiling observes counters.
void testTileListShape()
{
    constexpr std::uint32_t kChunk = 0x00200000;
    const auto              shape  = [&](std::uint32_t cursor)
    {
        return ClassifyTileList(kChunk, cursor);
    };
    // Records start at chunk + 4, 16 bytes each.
    UNSCOPED_INFO("a cursor at the first record is an empty list");
    REQUIRE((shape(kChunk + 4).empty && shape(kChunk + 4).records == 0 && !shape(kChunk + 4).misaligned));
    UNSCOPED_INFO("one record");
    REQUIRE((shape(kChunk + 4 + 16).records == 1 && !shape(kChunk + 4 + 16).empty && !shape(kChunk + 4 + 16).misaligned));
    UNSCOPED_INFO("a full chunk of records");
    REQUIRE(shape(kChunk + 4 + 16 * 263).records == 263);
    for (const std::uint32_t cursor : { kChunk + 4 + 8U, kChunk + 4 + 15U, kChunk + 4 + 17U, kChunk + 4 + 16 + 4U })
    {
        UNSCOPED_INFO("a cursor off a record boundary is misaligned");
        REQUIRE((shape(cursor).misaligned && !shape(cursor).empty && shape(cursor).records == 0));
    }
    for (const std::uint32_t cursor : { 0U, kChunk, kChunk + 3, kChunk - 16 })
    {
        UNSCOPED_INFO("a cursor before the first record is misaligned");
        REQUIRE((shape(cursor).misaligned && !shape(cursor).empty && shape(cursor).records == 0));
    }
    // The first record's address does not wrap around the 32-bit space.
    UNSCOPED_INFO("a chunk at the top of the address space does not wrap");
    REQUIRE((ClassifyTileList(0xFFFFFFFC, 0).misaligned && ClassifyTileList(0xFFFFFFFC, 0xFFFFFFFF).misaligned));

    DEV_DO(TakeTileListCounts());
    constexpr std::uint32_t kDevice = 0x1000;
    const auto              observe = [&](std::optional<std::uint32_t> chunk, std::optional<std::uint32_t> cursor)
    {
        ListMemory memory;
        if (chunk)
            memory.words[kDevice + kTileListChunkOffset] = *chunk;
        if (cursor)
            memory.words[kDevice + kTileListCursorOffset] = *cursor;
        ObserveTileList(memory, kDevice);
    };
    observe(kChunk, kChunk + 4 + 16 * 3);
    observe(kChunk, kChunk + 4 + 16 * 2);
    observe(kChunk, kChunk + 4);
    observe(kChunk, kChunk + 4 + 8);
    observe(kChunk, kChunk);
    observe(kChunk, std::nullopt);
    observe(std::nullopt, kChunk + 4);
    ListMemory none;
    ObserveTileList(none, 0);
    ObserveTileList(none, 0xFFFFFFF0);
#if REREVVED_DEVELOPER
    const auto counts = TakeTileListCounts();
    UNSCOPED_INFO("the list counters sum records, empty and misaligned brackets");
    REQUIRE((counts.records == 5 && counts.empty == 1 && counts.misaligned == 6));
    UNSCOPED_INFO("the list counters format");
    REQUIRE(FormatTileListCounts(counts) == " tiling_list_records=5 tiling_list_empty=1 tiling_list_misaligned=6");
    const auto taken = TakeTileListCounts();
    UNSCOPED_INFO("taking the list counters resets them");
    REQUIRE((taken.records == 0 && taken.empty == 0 && taken.misaligned == 0));
#endif

#if REREVVED_DEVELOPER
    // The consume counters carry the tiled fields in the timing format.
    IndexedBufferConsumeCounts consume;
    consume.consumed                                                                      = 3;
    consume.consumedTiled                                                                 = 2;
    consume.consumedTiledPrepass                                                          = 1;
    consume.consumedDirty                                                                 = 1;
    consume.consumedDirtyVertexFetch                                                      = 7;
    consume.fallback[static_cast<std::size_t>(IndexedBufferFallback::TiledState)]         = 4;
    consume.fallback[static_cast<std::size_t>(IndexedBufferFallback::DirtyMode)]          = 5;
    consume.fallback[static_cast<std::size_t>(IndexedBufferFallback::StackOverlap)]       = 6;
    consume.modeRow[2 * kFetchRouteCount + static_cast<std::size_t>(FetchRoute::Linkage)] = 5;
    consume.modeFold[0]                                                                   = 8;
    consume.modeFoldRefused[static_cast<std::size_t>(ModeFoldGuard::Sticky)]              = 9;
    consume.modeFoldRefused[static_cast<std::size_t>(ModeFoldGuard::Ring)]                = 2;
    consume.fetchMissServed                                                               = 11;
    consume.fetchMissFailed                                                               = 14;
    consume.fetchMissRefused[static_cast<std::size_t>(FetchMissRefusal::Busy)]            = 12;
    consume.fetchMissRefused[static_cast<std::size_t>(FetchMissRefusal::Alias)]           = 13;
    consume.prepassRefused[static_cast<std::size_t>(PrepassRefusal::Cursor)]              = 15;
    consume.prepassRefused[static_cast<std::size_t>(PrepassRefusal::DirtyZPrepass)]       = 16;
    UNSCOPED_INFO("the consume counters format with the tiled, dirty and dirty vertex fetch fields");
    REQUIRE(FormatIndexedBufferConsumeCounts(consume) ==
            " draw_consumed_indexed_buffer=3 draw_consumed_indexed_buffer_tiled=2 draw_consumed_indexed_buffer_tiled_prepass=1 draw_consumed_indexed_buffer_dirty=1 draw_consumed_indexed_buffer_dirty_vertex_fetch=7 "
            "draw_fallback_indexed_buffer_stack_overlap=6 "
            "draw_fallback_indexed_buffer_dirty_mode=5 draw_fallback_indexed_buffer_tiled_state=4 draw_mode_row_indexed_buffer_live_ps_f0_linkage=5 "
            "draw_mode_fold_indexed_buffer_null_ps=8 draw_mode_fold_refused_indexed_buffer_sticky=9 draw_mode_fold_refused_indexed_buffer_ring=2 draw_fetch_miss_indexed_buffer_served=11 "
            "draw_fetch_miss_indexed_buffer_failed=14 draw_fetch_miss_refused_indexed_buffer_busy=12 draw_fetch_miss_refused_indexed_buffer_alias=13 "
            "draw_prepass_refused_indexed_buffer_cursor=15 draw_prepass_refused_indexed_buffer_dirty_zprepass=16");

    // The wrapper counters name each wrapper's fields and reasons.
    UNSCOPED_INFO("the wrapper counters format with no fallback fields when none counted");
    REQUIRE(FormatUserPointerConsumeCounts({}) ==
            " draw_consumed_indexed_up=0 draw_consumed_nonindexed_up=0 draw_consumed_user_pointer_tiled=0 draw_consumed_user_pointer_dirty=0 draw_consumed_user_pointer_dirty_vertex_fetch=0");
    UserPointerConsumeCounts wrappers;
    wrappers.consumed                                                                 = { 3, 5 };
    wrappers.consumedTiled                                                            = 2;
    wrappers.consumedDirty                                                            = 1;
    wrappers.consumedDirtyVertexFetch                                                 = 2;
    wrappers.fallback[0][static_cast<std::size_t>(UserPointerFallback::Tiling)]       = 4;
    wrappers.fallback[0][static_cast<std::size_t>(UserPointerFallback::DirtyMode)]    = 6;
    wrappers.fallback[1][static_cast<std::size_t>(UserPointerFallback::Diagnostics)]  = 7;
    wrappers.fallback[0][static_cast<std::size_t>(UserPointerFallback::StackOverlap)] = 8;
    wrappers.fallback[1][static_cast<std::size_t>(UserPointerFallback::StackOverlap)] = 9;
    UNSCOPED_INFO("the wrapper counters format with the tiled, dirty and dirty vertex fetch fields and per-wrapper fallbacks");
    REQUIRE(FormatUserPointerConsumeCounts(wrappers) ==
            " draw_consumed_indexed_up=3 draw_consumed_nonindexed_up=5 draw_consumed_user_pointer_tiled=2 draw_consumed_user_pointer_dirty=1 draw_consumed_user_pointer_dirty_vertex_fetch=2"
            " draw_fallback_indexed_up_stack_overlap=8 draw_fallback_indexed_up_tiling=4 draw_fallback_indexed_up_dirty_mode=6"
            " draw_fallback_nonindexed_up_stack_overlap=9 draw_fallback_nonindexed_up_diagnostics=7");
#endif
}

void testSceneParser()
{
    std::string text;
    const auto  event = [&](std::uint64_t sequence, std::uint64_t frame, const char* kind, std::uint32_t entry, std::uint32_t caller)
    {
        // A nested multi-line array with lines starting with '[' precedes the fields.
        text += "[[events]]\nraw_matrix = [\n    [ 1, 2 ],\n    [ 3, 4 ]\n]\ncaller_lr = '" + std::to_string(caller) +
                "'\nentry = " + std::to_string(entry) + "\nframe = " + std::to_string(frame) + "\nkind = '" + kind +
                "'\nraw_r3_r10_u64 = [ '" + std::to_string(kGraphics) + "', '4' ]\nsequence = " + std::to_string(sequence) +
                "\n\n    [events.vs]\n    entry = 1\n    kind = 'draw'\n\n    [[events.bindings]]\n    base = 0\n\n";
    };
    event(1, 10, "create_begin", 0x8269AB90, 0x82000000);
    event(2, 10, "draw", 0x826A39F8, 0x8250C768);
    event(3, 10, "draw", 0x826A3568, 0x82303E90);
    event(4, 10, "draw", 0x826A3048, kIndexedUpLowererReturn);
    event(5, 10, "draw", 0x826A3000, 0x82304258);
    event(6, 10, "draw", 0x826A2B58, kNonindexedSinkReturn);
    event(7, 11, "draw", 0x826A3048, 0x82510BFC);
    event(8, 11, "draw", 0x826A39F8, 0x8250C768);
    std::vector<SceneDraw> draws;
    std::string            error;
    std::istringstream     stream(text);
    UNSCOPED_INFO("parser keeps only top-level draw fields");
    REQUIRE((loadSceneDraws(stream, draws, error) && draws.size() == 7 && draws[2].caller == kIndexedUpLowererReturn &&
             draws[2].graphics == kGraphics));
    const auto result = replaySceneDraws(draws);
    UNSCOPED_INFO("scene replay normalizes nested children and keeps direct lowerers");
    REQUIRE((result.totals.attempted == 5 && result.totals.nested == 2 && result.paired == 2 && result.frames.size() == 2 &&
             result.frames[0].attempted == 3 && result.frames[1].attempted == 2 &&
             reasonCount(result.totals.skipped, NativeDrawReason::NestingMismatch) == 0));

    for (const char* broken : { "[[events]]\nentry = 1\n", "[[events]]\nkind = \"draw\"\n", "[[events]]\nkind = 'draw'\nframe = '12\n", "[[events]]\nkind = 'draw'\nentry = 1\n", "[[events]]\nraw = [\n    [ 1 ]\n" })
    {
        std::istringstream bad(broken);
        UNSCOPED_INFO("parser rejects missing kind, foreign quoting, missing fields and open arrays");
        REQUIRE(!loadSceneDraws(bad, draws, error));
    }
}

int replayScene(const std::filesystem::path& events, const char* expected)
{
    std::vector<SceneDraw> draws;
    std::string            error;
    if (!loadSceneDraws(events, draws, error) || draws.empty())
    {
        std::cerr << (error.empty() ? "no draw events" : error) << '\n';
        return 1;
    }
    const auto result     = replaySceneDraws(draws);
    const auto mismatches = reasonCount(result.totals.skipped, NativeDrawReason::NestingMismatch);
    std::cout << "snapshots " << result.snapshots << " submissions " << result.totals.attempted << " nested "
              << result.totals.nested << " adjacent_pairs " << result.paired << " nesting_mismatch " << mismatches << '\n';
    for (std::size_t i = 0; i < result.frames.size(); ++i)
        std::cout << "frame " << result.captureFrames[i] << " submissions " << result.frames[i].attempted << " nested "
                  << result.frames[i].nested << '\n';
    if (result.snapshots != result.totals.attempted + result.totals.nested || result.paired != result.totals.nested ||
        mismatches != 0)
        return 1;
    return expected && result.totals.attempted != std::stoull(expected) ? 1 : 0;
}

// The fixture Originals, label adapter capture and import doubles for one case.
class DispatchFixtures
{
public:
    DispatchFixtures() = default;

    ~DispatchFixtures()
    {
#if REREVVED_DEVELOPER
        claimLabelAdapter = false;
#endif
    }

    DispatchFixtures(const DispatchFixtures&)            = delete;
    DispatchFixtures& operator=(const DispatchFixtures&) = delete;

private:
    using Import = rerevved::tests::guest_imports::ScopedImport;
#if REREVVED_DEVELOPER
    using LabelAdapterCapture = rerevved::gpu::diagnostics::LabelAdapterCapture;

    static rerevved::tests::production_observers::LabelAdapterObserver makeLabel()
    {
        rerevved::tests::production_observers::LabelAdapterObserver observer;
        observer.begin = [](const PPCContext&)
        {
            return claimLabelAdapter ? claimedAdapter<LabelAdapterCapture>() : std::shared_ptr<LabelAdapterCapture>{};
        };
        observer.finish = [](const std::shared_ptr<LabelAdapterCapture>&, std::uint32_t)
        {
        };
        observer.patch = [](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint64_t)
        {
        };
        observer.selection = [](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t)
        {
        };
        return observer;
    }

    rerevved::tests::production_observers::LabelAdapterObserver       label_{ makeLabel() };
    rerevved::tests::production_observers::ScopedLabelAdapterObserver labelScope_{ &label_ };
#endif
    rerevved::tests::guest_imports::ScopedFallbackImport originals_{ [](std::uint32_t address, PPCContext& ctx, std::uint8_t* base)
                                                                     {
                                                                         original(address, ctx, base);
                                                                     } };
    Import commit_{ 0x826A2FF0, fixtureSub826A2FF0 };
    Import lowerer_{ 0x826A3568, fixtureSub826A3568 };
    Import sink_{ 0x826A3000, fixtureSub826A3000 };
    Import buffer_{ 0x826A39F8, fixtureSub826A39F8 };
    Import raw1_{ 0x826AD150, fixtureSub826AD150 };
    Import raw2_{ 0x826A7040, fixtureSub826A7040 };
    Import raw3_{ 0x826A7138, fixtureSub826A7138 };
};

// native_hit_constant_delta: groups packed by a mask and applied over another image give the
// named groups of the first and the rest of the second.
void testHitDeltaPackApply()
{
    std::uint32_t seed = 0x1234567;
    const auto    next = [&]
    {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return seed;
    };
    using Image     = std::array<std::uint8_t, kHitDeltaImageBytes>;
    const auto fill = [&](Image& image)
    {
        for (auto& value : image)
            value = static_cast<std::uint8_t>(next());
    };
    // The groups by a plain loop over the bits, as the guest's masks name them.
    const auto check = [&](HitDeltaMasks masks, std::size_t groups)
    {
        Image base, full, packed{}, rebuilt, want;
        fill(base);
        fill(full);
        want                 = base;
        std::size_t expected = 0;
        for (std::size_t g = 0; g < kHitDeltaVertexGroups; ++g)
            if (masks.vertex >> (63 - g) & 1)
            {
                std::memcpy(want.data() + g * 64, full.data() + g * 64, 64);
                ++expected;
            }
        for (std::size_t g = 0; g < kHitDeltaPixelGroups; ++g)
            if (masks.pixel >> (63 - g) & 1)
            {
                std::memcpy(want.data() + (kHitDeltaVertexGroups + g) * 64, full.data() + (kHitDeltaVertexGroups + g) * 64, 64);
                ++expected;
            }
        UNSCOPED_INFO(std::format("masks {:016X}/{:016X} name {} groups", masks.vertex, masks.pixel, groups));
        REQUIRE((expected == groups && HitDeltaGroups(masks) == groups));
        const auto written = PackHitDelta(full, masks, packed);
        REQUIRE(written == groups * 64);
        rebuilt          = base;
        std::size_t read = 0;
        ForEachHitDeltaGroup(masks, [&](std::size_t offset)
                             {
                                 std::memcpy(rebuilt.data() + offset, packed.data() + read, kHitDeltaGroupBytes);
                                 read += kHitDeltaGroupBytes;
                             });
        REQUIRE(rebuilt == want);
    };
    const std::uint64_t top = std::uint64_t{ 1 } << 63;
    check({}, 0);
    check({ ~std::uint64_t{ 0 }, ~std::uint64_t{ 0 } }, 120);
    // The ends of each mask: group 0, the last vertex group, the last pixel group.
    check({ top, 0 }, 1);
    check({ 1, 0 }, 1);
    check({ 0, top }, 1);
    check({ 0, std::uint64_t{ 1 } << 8 }, 1);
    check({ top | 1, top | (std::uint64_t{ 1 } << 8) }, 4);
    // Bits past pixel group 55 name registers the shadow lacks and are ignored.
    check({ 0, 0xFF }, 0);
    check({ 0, 0xFF | (std::uint64_t{ 1 } << 8) }, 1);
    for (int i = 0; i < 64; ++i)
    {
        const HitDeltaMasks masks{ std::uint64_t{ next() } << 32 | next(), std::uint64_t{ next() } << 32 | next() };
        // The reference counts only the bits the shadow has groups for.
        const auto expected = std::size_t(std::popcount(masks.vertex)) + std::size_t(std::popcount(masks.pixel & kHitDeltaPixelBits));
        check(masks, expected);
    }

    // The packed groups follow the mask order: vertex ascending, then pixel ascending.
    Image full, packed{};
    fill(full);
    const auto written = PackHitDelta(full, { (top >> 5) | (top >> 2), top >> 7 }, packed);
    REQUIRE(written == 3 * 64);
    UNSCOPED_INFO("the first packed group is the first set bit's");
    REQUIRE(std::memcmp(packed.data(), full.data() + 2 * 64, 64) == 0);
    REQUIRE(std::memcmp(packed.data() + 64, full.data() + 5 * 64, 64) == 0);
    REQUIRE(std::memcmp(packed.data() + 128, full.data() + (kHitDeltaVertexGroups + 7) * 64, 64) == 0);
}

// The chain applies keyframes, deltas and verify samples in sequence and refuses the rest.
void testHitDeltaChain()
{
    using Image = std::array<std::uint8_t, kHitDeltaImageBytes>;
    // Bytes that differ within a word, so a swap shows.
    const auto filled = [](std::uint8_t value)
    {
        Image image;
        for (std::size_t i = 0; i < image.size(); ++i)
            image[i] = static_cast<std::uint8_t>(value ^ (i * 29));
        return image;
    };
    // The chain holds register bytes; a block holds guest words.
    const auto swapped = [](const Image& image)
    {
        Image out;
        SwapHitWords(out.data(), image.data(), image.size() / 4);
        return out;
    };
    const std::uint64_t top = std::uint64_t{ 1 } << 63;
    HitConstantChain    chain;
    const auto          full = filled(1);

    UNSCOPED_INFO("a delta with no keyframe before it is refused");
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Delta, 1, { top, 0 }, full) == HitChainStatus::SeqError);
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Full, 5, {}, full) == HitChainStatus::Applied);
    REQUIRE((chain.image == swapped(full) && chain.seq == 5 && chain.primed));

    // A delta holds its groups at the front.
    const auto delta = filled(9);
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Delta, 6, { top >> 3, std::uint64_t{ 1 } << 8 }, delta) == HitChainStatus::Applied);
    Image want = full;
    std::memcpy(want.data() + 3 * 64, delta.data(), 64);
    std::memcpy(want.data() + (kHitDeltaVertexGroups + 55) * 64, delta.data() + 64, 64);
    REQUIRE(chain.image == swapped(want));

    UNSCOPED_INFO("a skipped sequence number is refused and leaves the chain unprimed until a keyframe");
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Delta, 8, { top, 0 }, delta) == HitChainStatus::SeqError);
    REQUIRE(!chain.primed);
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Delta, 7, { top, 0 }, delta) == HitChainStatus::SeqError);
    const auto key = filled(3);
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Full, 9, {}, key) == HitChainStatus::Applied);
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Delta, 10, { top, 0 }, delta) == HitChainStatus::Applied);
    UNSCOPED_INFO("a repeated number is refused");
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Delta, 10, { top, 0 }, delta) == HitChainStatus::SeqError);

    // A verify sample checks its masks against its full bytes and leaves the full bytes.
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Full, 20, {}, key) == HitChainStatus::Applied);
    Image sample = key;
    std::memset(sample.data() + 64, 7, 64);
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Verify, 21, { top >> 1, 0 }, sample) == HitChainStatus::Verified);
    REQUIRE((chain.image == swapped(sample) && chain.seq == 21));
    std::memset(sample.data() + 5 * 64, 6, 64);
    REQUIRE(ApplyHitConstants(chain, HitConstantKind::Verify, 22, { top >> 1, 0 }, sample) == HitChainStatus::Mismatch);
    UNSCOPED_INFO("the full bytes are adopted whatever the verdict");
    REQUIRE((chain.image == swapped(sample) && chain.seq == 22 && chain.primed));

    // Packed deltas of the edge masks, applied over a keyframe, give the swapped next image.
    const std::uint64_t low     = 1;
    const HitDeltaMasks edges[] = { {}, { ~std::uint64_t{ 0 }, ~std::uint64_t{ 0 } }, { top, 0 }, { low, 0 }, { 0, top }, { 0, low << 8 }, { 0, 0xFF }, { top | low, top | (low << 8) } };
    for (const auto& masks : edges)
    {
        const auto before = filled(11);
        auto       after  = before;
        ForEachHitDeltaGroup(masks, [&](std::size_t offset)
                             {
                                 for (std::size_t i = 0; i < 64; ++i)
                                     after[offset + i] = static_cast<std::uint8_t>(~before[offset + i]);
                             });
        Image packed{};
        PackHitDelta(after, masks, packed);
        HitConstantChain edge;
        REQUIRE(ApplyHitConstants(edge, HitConstantKind::Full, 1, {}, before) == HitChainStatus::Applied);
        REQUIRE(ApplyHitConstants(edge, HitConstantKind::Delta, 2, masks, packed) == HitChainStatus::Applied);
        UNSCOPED_INFO("a delta of the masks forms the next image; bits past the pixel groups name nothing");
        REQUIRE(edge.image == swapped(after));
        REQUIRE(ApplyHitConstants(edge, HitConstantKind::Verify, 3, masks, after) == HitChainStatus::Verified);
    }
}

// Which hits are keyframes: the first, one after any invalidation, one past the threshold.
void testHitDeltaProducer()
{
    const std::uint64_t top = std::uint64_t{ 1 } << 63;
    const auto          me  = std::this_thread::get_id();
    constexpr auto      g   = kGraphics;
    using Count             = NativeDrawHitChainCount;
    const auto snap0        = NativeDrawHitChainSnapshot();
    const auto since        = [&](Count which)
    {
        return NativeDrawHitChainSnapshot()[std::size_t(which)] - snap0[std::size_t(which)];
    };

    HitDeltaProducer producer;
    producer.Enable(0);
    const HitDeltaMasks a{ top >> 4, top >> 9 }, b{ top >> 10, top >> 1 };
    producer.NoteRoot(me, g, &a);
    auto stage = producer.Next(me, g);
    UNSCOPED_INFO("the first hit is a keyframe");
    REQUIRE((stage.kind == HitConstantKind::Full && stage.seq == 1));
    producer.NoteRoot(me, g, &a);
    stage = producer.Next(me, g);
    REQUIRE((stage.kind == HitConstantKind::Delta && stage.masks == a && stage.seq == 2));
    // Roots between two hits add up, and a hit starts the next sum empty.
    producer.NoteRoot(me, g, &a);
    producer.NoteRoot(me, g, &b);
    stage = producer.Next(me, g);
    REQUIRE((stage.kind == HitConstantKind::Delta && stage.masks == HitDeltaMasks{ a.vertex | b.vertex, a.pixel | b.pixel }));
    stage = producer.Next(me, g);
    UNSCOPED_INFO("a hit after no root names no group");
    REQUIRE((stage.kind == HitConstantKind::Delta && stage.masks == HitDeltaMasks{}));

    // The masks the shadow holds at capture join those the root read.
    producer.NoteRoot(me, g, &a);
    stage = producer.Next(me, g, b);
    UNSCOPED_INFO("masks read at capture are added before the decision");
    REQUIRE((stage.kind == HitConstantKind::Delta && stage.masks == HitDeltaMasks{ a.vertex | b.vertex, a.pixel | b.pixel }));

    // The threshold is half the groups: 60 is a delta, 61 a keyframe.
    HitDeltaMasks sixty{ ~std::uint64_t{ 0 } << 4, 0 };
    REQUIRE(HitDeltaGroups(sixty) == 60);
    producer.NoteRoot(me, g, &sixty);
    stage = producer.Next(me, g);
    REQUIRE((stage.kind == HitConstantKind::Delta && HitDeltaGroups(stage.masks) == 60));
    sixty.vertex = ~std::uint64_t{ 0 } << 3;
    producer.NoteRoot(me, g, &sixty);
    stage = producer.Next(me, g);
    UNSCOPED_INFO("more than half the groups is a keyframe");
    REQUIRE((stage.kind == HitConstantKind::Full && HitDeltaGroups(sixty) == 61));
    // A keyframe leaves the chain standing.
    producer.NoteRoot(me, g, &a);
    REQUIRE(producer.Next(me, g).kind == HitConstantKind::Delta);

    // Pixel bits past group 55 are ignored, so they never count toward the threshold.
    const HitDeltaMasks beyond{ 0, 0xFF };
    producer.NoteRoot(me, g, &beyond);
    stage = producer.Next(me, g);
    REQUIRE((stage.kind == HitConstantKind::Delta && stage.masks == HitDeltaMasks{}));

    // Masks that cannot be read, and a break, each make the next hit a keyframe and the one after a delta.
    const auto breaksBefore = since(Count::Break);
    const auto expectKey    = [&](const char* what)
    {
        UNSCOPED_INFO(what);
        producer.NoteRoot(me, g, &a);
        REQUIRE(producer.Next(me, g).kind == HitConstantKind::Full);
        producer.NoteRoot(me, g, &a);
        REQUIRE(producer.Next(me, g).kind == HitConstantKind::Delta);
    };
    producer.NoteRoot(me, g, nullptr);
    expectKey("masks that cannot be read");
    producer.Break();
    expectKey("an explicit break");
    UNSCOPED_INFO("each break of a standing chain is counted once");
    REQUIRE(since(Count::Break) - breaksBefore == 2);
    producer.Break();
    producer.Break();
    REQUIRE(since(Count::Break) - breaksBefore == 3);

    // A root begun before a break stages a keyframe, and that keyframe does not
    // restart the chain: the root may have flushed groups the accumulator lost.
    producer.NoteRoot(me, g, &a);
    REQUIRE(producer.Next(me, g).kind == HitConstantKind::Full);
    producer.NoteRoot(me, g, &a);
    REQUIRE(producer.Next(me, g).kind == HitConstantKind::Delta);
    producer.NoteRoot(me, g, &a);
    producer.Break();
    stage = producer.Next(me, g);
    UNSCOPED_INFO("a root begun before a break stages a keyframe");
    REQUIRE((stage.kind == HitConstantKind::Full && stage.seq != 0));
    producer.NoteRoot(me, g, &a);
    stage = producer.Next(me, g);
    UNSCOPED_INFO("the stale root's keyframe did not restart the chain");
    REQUIRE(stage.kind == HitConstantKind::Full);
    producer.NoteRoot(me, g, &a);
    REQUIRE(producer.Next(me, g).kind == HitConstantKind::Delta);

    // A hit with no root of its own since the break is stale too.
    producer.Break();
    UNSCOPED_INFO("a hit staged with no root since the break is a keyframe");
    REQUIRE(producer.Next(me, g).kind == HitConstantKind::Full);

    // A change of thread or device turns deltas off; they come back after a frame that
    // saw no change, so the frame after a hand-over is still off.
    {
        // An id no live thread holds, standing for another guest thread.
        std::thread::id other;
        std::thread([&]
                    {
                        other = std::this_thread::get_id();
                    })
            .join();
        const auto hit = [&](HitDeltaProducer& p, std::thread::id who, std::uint32_t device = g)
        {
            p.NoteRoot(who, device, &a);
            return p.Next(who, device);
        };
        const auto outside = [](const HitDeltaProducer::Stage& got)
        {
            return got.kind == HitConstantKind::Full && got.seq == 0;
        };

        HitDeltaProducer p;
        p.Enable(0);
        REQUIRE(hit(p, me).kind == HitConstantKind::Full);
        REQUIRE(hit(p, me).kind == HitConstantKind::Delta);
        const auto before = since(Count::Break);
        UNSCOPED_INFO("the hit of the thread that took over is outside the chain");
        REQUIRE(outside(hit(p, other)));
        UNSCOPED_INFO("a change is counted once");
        REQUIRE(since(Count::Break) - before == 1);
        UNSCOPED_INFO("alternating threads in one frame never stage a delta");
        for (int i = 0; i < 4; ++i)
            REQUIRE((outside(hit(p, me)) && outside(hit(p, other))));
        // The thread that follows the hand-over ends the frame, then draws two frames alone.
        REQUIRE(outside(hit(p, me)));
        p.CloseFrame();
        UNSCOPED_INFO("the frame after the one that saw the change is off");
        REQUIRE((outside(hit(p, me)) && outside(hit(p, me))));
        p.CloseFrame();
        UNSCOPED_INFO("the first hit of the frame after that is a keyframe in the chain");
        stage = hit(p, me);
        REQUIRE((stage.kind == HitConstantKind::Full && stage.seq != 0));
        REQUIRE(hit(p, me).kind == HitConstantKind::Delta);
        // A frame with no change leaves deltas on and ends the chain as a break does.
        p.CloseFrame();
        UNSCOPED_INFO("a frame close with no change keeps deltas on");
        stage = hit(p, me);
        REQUIRE((stage.kind == HitConstantKind::Full && stage.seq != 0));
        REQUIRE(hit(p, me).kind == HitConstantKind::Delta);

        // A foreign root in every frame keeps deltas off.
        HitDeltaProducer busy;
        busy.Enable(0);
        REQUIRE(hit(busy, me).kind == HitConstantKind::Full);
        for (int frame = 0; frame < 6; ++frame)
        {
            REQUIRE((outside(hit(busy, frame % 2 ? me : other)) && outside(hit(busy, frame % 2 ? me : other))));
            busy.CloseFrame();
        }

        // Install and removal end the chain but leave deltas as they are.
        HitDeltaProducer held;
        held.Enable(0);
        REQUIRE(hit(held, me).kind == HitConstantKind::Full);
        REQUIRE(outside(hit(held, other)));
        held.Break();
        UNSCOPED_INFO("a break does not bring deltas back");
        REQUIRE(outside(hit(held, other)));

        // A hit staged by another thread with no root of its own is a change too.
        HitDeltaProducer lone;
        lone.Enable(0);
        REQUIRE(hit(lone, me).kind == HitConstantKind::Full);
        REQUIRE(outside(lone.Next(other, g)));
        REQUIRE(outside(hit(lone, other)));

        // So is another device.
        HitDeltaProducer device;
        device.Enable(0);
        REQUIRE(hit(device, me).kind == HitConstantKind::Full);
        REQUIRE(hit(device, me).kind == HitConstantKind::Delta);
        UNSCOPED_INFO("a root of another device is a change");
        REQUIRE(outside(hit(device, me, g + 0x4000)));
        device.CloseFrame();
        REQUIRE(outside(hit(device, me, g + 0x4000)));
        device.CloseFrame();
        stage = hit(device, me, g + 0x4000);
        REQUIRE((stage.kind == HitConstantKind::Full && stage.seq != 0));
        REQUIRE(hit(device, me, g + 0x4000).kind == HitConstantKind::Delta);
    }

    // Every Nth delta is a verify sample, carrying its masks; a sample is also a keyframe.
    HitDeltaProducer sampled;
    sampled.Enable(3);
    const auto sampledBefore = NativeDrawHitChainSnapshot();
    sampled.NoteRoot(me, g, &a);
    REQUIRE(sampled.Next(me, g).kind == HitConstantKind::Full);
    std::string kinds;
    for (int i = 0; i < 6; ++i)
    {
        sampled.NoteRoot(me, g, &b);
        const auto next = sampled.Next(me, g);
        kinds += next.kind == HitConstantKind::Delta ? 'd' : next.kind == HitConstantKind::Verify ? 'v'
                                                                                                  : 'k';
        if (next.kind == HitConstantKind::Verify)
            REQUIRE(next.masks == b);
    }
    UNSCOPED_INFO("kinds: " + kinds);
    REQUIRE(kinds == "ddvddv");
    const auto sampledAfter = NativeDrawHitChainSnapshot();
    UNSCOPED_INFO("the keyframe count includes the verify samples");
    REQUIRE((sampledAfter[std::size_t(Count::Keyframe)] - sampledBefore[std::size_t(Count::Keyframe)] == 3 &&
             sampledAfter[std::size_t(Count::Delta)] - sampledBefore[std::size_t(Count::Delta)] == 4));
}

std::atomic<bool> failMaskReads{ false };
// A break that lands between a root's mask read and its staging.
std::atomic<bool> breakInRoot{ false };

bool maskedFixtureRead(const std::uint8_t* base, std::uint32_t address, std::uint32_t& value)
{
    if (failMaskReads.load(std::memory_order_relaxed) && address >= kGraphics && address < kGraphics + 0x10)
        return false;
    return readFixture(base, address, value);
}

// Roots feed the accumulator and each invalidation ends the chain, through a real dispatcher.
void testHitDeltaDispatch()
{
    constexpr std::uint32_t kHit = 0x8250C768, kOther = 0x82304258;
    using Count             = NativeDrawHitChainCount;
    const std::uint64_t top = std::uint64_t{ 1 } << 63;

    struct Staged
    {
        HitConstantKind kind;
        HitDeltaMasks   masks;
        std::uint64_t   seq;
        bool            chained;
    };

    struct Seen
    {
        std::mutex                  mutex;
        std::vector<Staged>         staged;
        std::vector<HitChainStatus> applied;
    };

    const auto make = [](bool delta, std::shared_ptr<Seen> seen)
    {
        auto config             = skipConfig();
        config.read             = maskedFixtureRead;
        config.splitWorker      = true;
        config.hitConstantDelta = delta;
        config.began            = [seen](const NativeDrawSubmission& submission)
        {
            if (submission.caller != kHit)
                return;
            auto& hit = StageNativeDrawHit();
            hit.block.constants.fill(0);
            Staged     staged{ HitConstantKind::Full, {}, 0, false };
            const auto root = CurrentNativeDrawRoot();
            if (root.hitDelta)
            {
                if (breakInRoot.load(std::memory_order_relaxed))
                    root.hitDelta->producer.Break();
                const auto stage = root.hitDelta->producer.Next(std::this_thread::get_id(), submission.Graphics());
                hit.block.kind   = stage.kind;
                hit.block.masks  = stage.masks;
                hit.block.seq    = stage.seq;
                hit.delta        = root.hitDelta;
                staged           = { stage.kind, stage.masks, stage.seq, true };
            }
            std::lock_guard lock(seen->mutex);
            seen->staged.push_back(staged);
            PublishNativeDrawHit();
        };
        config.hitBegan = [seen](const NativeDrawSubmission&, NativeDrawHit& hit)
        {
            if (!hit.delta || !hit.block.seq)
                return;
            std::lock_guard chain(hit.delta->chain.mutex);
            const auto      status = ApplyHitConstants(hit.delta->chain, hit.block.kind, hit.block.seq, hit.block.masks, HitConstantView(hit.block.constants));
            std::lock_guard lock(seen->mutex);
            seen->applied.push_back(status);
        };
        return config;
    };
    auto       memory   = guestMemory();
    const auto setMasks = [&](HitDeltaMasks masks)
    {
        store(memory.data(), kGraphics + 0, std::uint32_t(masks.vertex >> 32));
        store(memory.data(), kGraphics + 4, std::uint32_t(masks.vertex));
        store(memory.data(), kGraphics + 8, std::uint32_t(masks.pixel >> 32));
        store(memory.data(), kGraphics + 12, std::uint32_t(masks.pixel));
    };
    const auto root = [&](std::uint32_t caller)
    {
        auto ctx = entry(caller);
        if (caller == kOther)
            sub_826A3000(ctx, memory.data());
        else
            sub_826A39F8(ctx, memory.data());
    };
    const auto lastKind = [&](Seen& seen)
    {
        DrainNativeDraws();
        std::lock_guard lock(seen.mutex);
        return seen.staged.back().kind;
    };

    auto seen = std::make_shared<Seen>();
    {
        ScopedDispatcher dispatcher(make(true, seen));
        install(dispatcher);
        const auto          before = NativeDrawHitChainSnapshot();
        const HitDeltaMasks M1{ top, 0 }, M2{ (top >> 3) | (top >> 9), top >> 7 };
        const HitDeltaMasks M3{ top >> 1, 0 }, M4{ 0, top >> 2 };
        const HitDeltaMasks small{ top >> 4, 0 };

        setMasks(M1);
        root(kHit);
        UNSCOPED_INFO("the first hit after an install is a keyframe");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);
        setMasks(M2);
        root(kHit);
        {
            DrainNativeDraws();
            std::lock_guard lock(seen->mutex);
            UNSCOPED_INFO("the next hit is a delta of the root's pending masks");
            REQUIRE((seen->staged.back().kind == HitConstantKind::Delta && seen->staged.back().masks == M2 && seen->staged.back().seq == 2));
        }
        // A root that is not a hit still adds its masks.
        setMasks(M3);
        root(kOther);
        setMasks(M4);
        root(kHit);
        {
            DrainNativeDraws();
            std::lock_guard lock(seen->mutex);
            UNSCOPED_INFO("masks read by a root of another hook are part of the next hit's delta");
            REQUIRE((seen->staged.back().kind == HitConstantKind::Delta && seen->staged.back().masks == HitDeltaMasks{ M3.vertex, M4.pixel }));
        }
        setMasks({ ~std::uint64_t{ 0 }, 0 });
        root(kHit);
        UNSCOPED_INFO("masks over the threshold make a keyframe");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);

        setMasks(small);
        root(kHit);
        REQUIRE(lastKind(*seen) == HitConstantKind::Delta);

        // A break after the root read its masks and before it stages its hit.
        breakInRoot = true;
        root(kHit);
        breakInRoot = false;
        UNSCOPED_INFO("a root begun before a break stages a keyframe");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);
        root(kHit);
        UNSCOPED_INFO("that keyframe did not restart the chain");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);
        root(kHit);
        REQUIRE(lastKind(*seen) == HitConstantKind::Delta);

        // Masks that cannot be read.
        failMaskReads = true;
        root(kHit);
        failMaskReads = false;
        UNSCOPED_INFO("unreadable masks end the chain");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);
        root(kHit);
        REQUIRE(lastKind(*seen) == HitConstantKind::Delta);

        // A frame close.
        dispatcher.CloseFrame();
        root(kHit);
        UNSCOPED_INFO("a frame close ends the chain");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);
        root(kHit);
        REQUIRE(lastKind(*seen) == HitConstantKind::Delta);

        // A staged hit that is dropped leaves no gap the next one would have to bridge.
        std::size_t stagedBefore;
        {
            DrainNativeDraws();
            std::lock_guard lock(seen->mutex);
            stagedBefore = seen->staged.size();
        }
        originalThrows = true;
        auto ctx       = entry(kHit);
        try
        {
            sub_826A3568(ctx, memory.data());
        }
        catch (const std::runtime_error&)
        {
        }
        originalThrows = false;
        DrainNativeDraws();
        {
            std::lock_guard lock(seen->mutex);
            UNSCOPED_INFO("the unwound root staged a delta that was never applied");
            REQUIRE((seen->staged.size() == stagedBefore + 1 && seen->staged.back().kind == HitConstantKind::Delta));
        }
        root(kHit);
        UNSCOPED_INFO("after a dropped hit the next one is a keyframe");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);
        root(kHit);
        REQUIRE(lastKind(*seen) == HitConstantKind::Delta);

        // A dispatcher install.
        DrainNativeDraws();
        remove();
        install(dispatcher);
        root(kHit);
        UNSCOPED_INFO("an install ends the chain");
        REQUIRE(lastKind(*seen) == HitConstantKind::Full);
        root(kHit);
        REQUIRE(lastKind(*seen) == HitConstantKind::Delta);
        DrainNativeDraws();
        remove();

        const auto after = NativeDrawHitChainSnapshot();
        const auto diff  = [&](Count which)
        {
            return after[std::size_t(which)] - before[std::size_t(which)];
        };
        std::lock_guard lock(seen->mutex);
        UNSCOPED_INFO("every applied hit followed its chain");
        REQUIRE(std::ranges::all_of(seen->applied, [](HitChainStatus status)
                                    {
                                        return status == HitChainStatus::Applied;
                                    }));
        std::uint64_t keyframes = 0, deltas = 0, groups = 0;
        for (const auto& staged : seen->staged)
        {
            keyframes += staged.kind == HitConstantKind::Full;
            deltas += staged.kind == HitConstantKind::Delta;
            groups += staged.kind == HitConstantKind::Delta ? HitDeltaGroups(staged.masks) : 0;
        }
        UNSCOPED_INFO("the counters follow the staged hits");
        REQUIRE((diff(Count::Keyframe) == keyframes && diff(Count::Delta) == deltas && diff(Count::DeltaGroup) == groups && diff(Count::SeqError) == 0));
        // A break in a root, unreadable masks, a frame close, a dropped hit and a removal.
        UNSCOPED_INFO("the chain was broken by each invalidation above");
        REQUIRE(diff(Count::Break) >= 5);
    }

    // A hand-over between guest threads pauses deltas until a frame passes with no change.
    {
        auto             handover = std::make_shared<Seen>();
        ScopedDispatcher dispatcher(make(true, handover));
        install(dispatcher);
        setMasks({ top, 0 });
        const auto staged = [&]
        {
            DrainNativeDraws();
            std::lock_guard lock(handover->mutex);
            return handover->staged.back();
        };
        const auto fullOutside = [&](const char* what)
        {
            const auto last = staged();
            UNSCOPED_INFO(what);
            REQUIRE((last.kind == HitConstantKind::Full && last.seq == 0));
        };
        root(kHit);
        root(kHit);
        REQUIRE(staged().kind == HitConstantKind::Delta);
        const auto  before = NativeDrawHitChainSnapshot()[std::size_t(Count::Break)];
        std::thread other([&]
                          {
                              root(kOther);
                          });
        other.join();
        root(kHit);
        fullOutside("the hit after a root of another thread is outside the chain");
        root(kHit);
        fullOutside("and so is every hit after it in the frame");
        UNSCOPED_INFO("the hand-over counts one break for each of its two changes");
        REQUIRE(NativeDrawHitChainSnapshot()[std::size_t(Count::Break)] - before == 2);
        dispatcher.CloseFrame();
        root(kHit);
        fullOutside("the frame after the change is off");
        root(kHit);
        fullOutside("the whole of it");
        dispatcher.CloseFrame();
        root(kHit);
        {
            const auto first = staged();
            UNSCOPED_INFO("the frame after that starts a chain");
            REQUIRE((first.kind == HitConstantKind::Full && first.seq != 0));
        }
        root(kHit);
        REQUIRE(staged().kind == HitConstantKind::Delta);

        // A foreign root in every frame keeps deltas off.
        for (int frame = 0; frame < 3; ++frame)
        {
            std::thread again([&]
                              {
                                  root(kOther);
                              });
            again.join();
            root(kHit);
            fullOutside("a foreign root in each frame keeps deltas off");
            dispatcher.CloseFrame();
        }
        root(kHit);
        fullOutside("a frame after those that saw a change is still off");
        DrainNativeDraws();
        remove();
        std::lock_guard lock(handover->mutex);
        REQUIRE(std::ranges::all_of(handover->applied, [](HitChainStatus status)
                                    {
                                        return status == HitChainStatus::Applied;
                                    }));
    }

    // With the option off no chain exists, no mask is read, and no chain counter moves.
    {
        auto             offSeen = std::make_shared<Seen>();
        auto             onSeen  = std::make_shared<Seen>();
        ScopedDispatcher off(make(false, offSeen)), on(make(true, onSeen));
        const auto       before = NativeDrawHitChainSnapshot();
        setMasks({ top, top });
        install(off);
        const auto offReads0 = fixtureReads.load();
        root(kHit);
        root(kHit);
        DrainNativeDraws();
        const auto offReads = fixtureReads.load() - offReads0;
        remove();
        install(on);
        const auto onReads0 = fixtureReads.load();
        root(kHit);
        root(kHit);
        DrainNativeDraws();
        const auto onReads = fixtureReads.load() - onReads0;
        remove();
        UNSCOPED_INFO("with the option off a hit holds a full copy and is not chained");
        {
            std::lock_guard lock(offSeen->mutex);
            REQUIRE((offSeen->staged.size() == 2 && !offSeen->staged[0].chained && !offSeen->staged[1].chained && offSeen->applied.empty()));
        }
        UNSCOPED_INFO("the option reads four mask words per root and nothing else");
        REQUIRE(onReads == offReads + 8);
        const auto after = NativeDrawHitChainSnapshot();
        const auto moved = [&](Count which)
        {
            return after[std::size_t(which)] - before[std::size_t(which)];
        };
        UNSCOPED_INFO("only the chained dispatcher counted");
        REQUIRE((moved(Count::Keyframe) == 1 && moved(Count::Delta) == 1));
    }
}

void runHitConstantDelta()
{
    DispatchFixtures fixtures;
    UNSCOPED_INFO("the chain fields are logged only once a dispatcher has the option on");
    REQUIRE(FormatNativeDrawSplit({}).find("hit_keyframes") == std::string::npos);
    testHitDeltaPackApply();
    testHitDeltaChain();
    testHitDeltaProducer();
    REQUIRE(FormatNativeDrawSplit({}).find(" hit_keyframes=") != std::string::npos);
    testHitDeltaDispatch();
}

// native_shadow_record builds, applies and compares at each root, and changes nothing the draw does.
void runShadowRecord()
{
    DispatchFixtures        fixtures;
    constexpr std::uint32_t kCaller = 0x8250C768;
    const auto              totals  = []
    {
        return SnapshotNativeDrawShadowRecordCounts();
    };
    auto       memory = guestMemory();
    const auto root   = [&]
    {
        auto ctx = entry(kCaller);
        sub_826A39F8(ctx, memory.data());
    };
    const auto setDirty = [&](std::uint32_t offset, std::uint64_t value)
    {
        store(memory.data(), kGraphics + offset, std::uint32_t(value >> 32));
        store(memory.data(), kGraphics + offset + 4, std::uint32_t(value));
    };
    const auto bump = [&](std::uint32_t offset)
    {
        store(memory.data(), kGraphics + offset, load(memory.data(), kGraphics + offset) ^ 0x00FF00FFU);
    };

    {
        auto config               = skipConfig();
        config.read               = maskedFixtureRead;
        config.shadowRecord       = true;
        config.shadowRecordVerify = 1;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);

        auto before = totals();
        root();
        auto now = totals();
        UNSCOPED_INFO("the first root of a thread and device is a keyframe that is not compared");
        REQUIRE((now.records == before.records + 1 && now.keyframes == before.keyframes + 1 && now.verified == before.verified));
        UNSCOPED_INFO("a keyframe carries the whole shadow");
        REQUIRE(now.recordBytes == before.recordBytes + 4 + 0x3500);

        before = now;
        root();
        now = totals();
        UNSCOPED_INFO("a compared record carries the head, the one pixel group the fixture draw marked, the pixel float tail, and the registers through the tail");
        REQUIRE((now.records == before.records + 1 && now.keyframes == before.keyframes && now.verified == before.verified + 1 && now.mismatchRecords == before.mismatchRecords));
        REQUIRE((now.selectedBytes == before.selectedBytes + 64 && now.recordBytes == before.recordBytes + 4 * 4 + 0x480 + 64 + 0x200 + (0x3500 - 0x2880)));

        // Vertex group 2 changed, with its bit set.
        bump(0x780 + 64 * 2 + 4);
        setDirty(0x00, std::uint64_t{ 1 } << (63 - 2));
        before = now;
        root();
        now = totals();
        UNSCOPED_INFO("a change with its dirty bit is carried by the record");
        REQUIRE((now.verified == before.verified + 1 && now.mismatchRecords == before.mismatchRecords && now.selectedBytes == before.selectedBytes + 64 + 64));
        setDirty(0x00, 0);

        // Pixel group 10 changed with no bit: the miss the compare exists to find.
        bump(0x1780 + 64 * 10 + 8);
        before = now;
        root();
        now                = totals();
        const auto psFloat = static_cast<std::size_t>(ShadowArea::PixelFloat);
        UNSCOPED_INFO("a change without its bit is a mismatch in its area, with no cause");
        REQUIRE((now.mismatchRecords == before.mismatchRecords + 1 && now.mismatchWords == before.mismatchWords + 1));
        REQUIRE((now.areaWords[psFloat] == before.areaWords[psFloat] + 1 && now.none == before.none + 1));
        REQUIRE((now.afterClear == before.afterClear && now.afterResolve == before.afterResolve && now.shaderChanged == before.shaderChanged));

        before = now;
        root();
        now = totals();
        UNSCOPED_INFO("the record after a mismatch is a keyframe");
        REQUIRE((now.keyframes == before.keyframes + 1 && now.verified == before.verified && now.mismatchRecords == before.mismatchRecords));
        before = now;
        root();
        now = totals();
        UNSCOPED_INFO("the miss does not repeat");
        REQUIRE((now.verified == before.verified + 1 && now.mismatchRecords == before.mismatchRecords));

        // A Clear, then a Resolve, then a shader change, each before a miss.
        before = now;
        NoteShadowRecordEvent(ShadowRecordEvent::Clear);
        bump(0x1780 + 64 * 10 + 8);
        root();
        now = totals();
        UNSCOPED_INFO("a Clear before the record tags its mismatch");
        REQUIRE((now.mismatchRecords == before.mismatchRecords + 1 && now.afterClear == before.afterClear + 1 && now.none == before.none));
        root();
        root();

        before = totals();
        NoteShadowRecordEvent(ShadowRecordEvent::Resolve);
        bump(0x780 + 64 * 20);
        root();
        now = totals();
        UNSCOPED_INFO("a Resolve before the record tags its mismatch");
        REQUIRE((now.mismatchRecords == before.mismatchRecords + 1 && now.afterResolve == before.afterResolve + 1 && now.afterClear == before.afterClear));
        root();
        root();

        before = totals();
        store(memory.data(), kGraphics + 0x3194, 0x2100);
        bump(0x1780 + 64 * 11);
        root();
        now = totals();
        UNSCOPED_INFO("a pixel shader change tags its mismatch");
        REQUIRE((now.mismatchRecords == before.mismatchRecords + 1 && now.shaderChanged == before.shaderChanged + 1 && now.none == before.none));
        root();

        // An unreadable shadow is counted and skipped, and the next record is a keyframe.
        before        = totals();
        failMaskReads = true;
        root();
        failMaskReads = false;
        now           = totals();
        UNSCOPED_INFO("an unreadable shadow makes no record");
        REQUIRE((now.unreadable == before.unreadable + 1 && now.records == before.records));
        before = totals();
        root();
        now = totals();
        UNSCOPED_INFO("the record after an unreadable shadow is a keyframe");
        REQUIRE((now.records == before.records + 1 && now.keyframes == before.keyframes + 1));

        // Another thread has its own running copy.
        before = totals();
        std::thread([&]
                    {
                        root();
                    })
            .join();
        now = totals();
        UNSCOPED_INFO("a thread without a running copy starts with a keyframe");
        REQUIRE((now.records == before.records + 1 && now.keyframes == before.keyframes + 1));
        remove();
    }

    {
        auto config               = skipConfig();
        config.shadowRecord       = true;
        config.shadowRecordVerify = 3;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        const auto before = totals();
        for (int i = 0; i < 7; ++i)
            root();
        const auto now = totals();
        UNSCOPED_INFO("with verify 3 two of the six records after the keyframe are compared");
        REQUIRE((now.records == before.records + 7 && now.verified == before.verified + 2));
        remove();
    }

    {
        auto config               = skipConfig();
        config.shadowRecord       = true;
        config.shadowRecordVerify = 0;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        const auto before = totals();
        for (int i = 0; i < 4; ++i)
            root();
        const auto now = totals();
        UNSCOPED_INFO("verify 0 never compares");
        REQUIRE((now.records == before.records + 4 && now.verified == before.verified));
        remove();
    }

    // A tag belongs to one device's running copy, and a fifth device on a thread evicts one.
    {
        auto config               = skipConfig();
        config.shadowRecord       = true;
        config.shadowRecordVerify = 1;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        ShadowRecordCounts first, second, third;
        std::thread([&]
                    {
                        // The fixture's devices overlap, so the miss is made where both copies see it.
                        const auto rootAt = [&](std::uint32_t graphics)
                        {
                            auto ctx   = entry(kCaller);
                            ctx.r3.u64 = graphics;
                            sub_826A39F8(ctx, memory.data());
                        };
                        rootAt(0x100);
                        rootAt(0x200);
                        NoteShadowRecordEvent(ShadowRecordEvent::Clear);
                        rootAt(0x200);
                        first = totals();
                        store(memory.data(), 0x100 + 0x1780 + 64 * 10 + 8, 0x12345678);
                        rootAt(0x200);
                        second = totals();
                        rootAt(0x100);
                        third = totals();
                    })
            .join();
        UNSCOPED_INFO("the other device's record does not take this copy's Clear");
        REQUIRE((second.mismatchRecords == first.mismatchRecords + 1 && second.none == first.none + 1 && second.afterClear == first.afterClear));
        REQUIRE((third.mismatchRecords == second.mismatchRecords + 1 && third.afterClear == second.afterClear + 1 && third.none == second.none));
        remove();
    }
    {
        auto config               = skipConfig();
        config.shadowRecord       = true;
        config.shadowRecordVerify = 0;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        const auto before = totals();
        std::thread([&]
                    {
                        for (const std::uint32_t graphics : { 0x100U, 0x180U, 0x200U, 0x280U, 0x300U, 0x100U })
                        {
                            auto ctx   = entry(kCaller);
                            ctx.r3.u64 = graphics;
                            sub_826A39F8(ctx, memory.data());
                        }
                    })
            .join();
        const auto now = totals();
        UNSCOPED_INFO("a fifth device replaces one copy, and the replaced device starts with a keyframe");
        REQUIRE((now.evictions == before.evictions + 2 && now.records == before.records + 6 && now.keyframes == before.keyframes + 6));
        remove();
    }

    // Off: no record, no extra reads, no event noted. On: one more read of the whole shadow.
    std::uint64_t offReads = 0;
    {
        ScopedDispatcher dispatcher(skipConfig());
        install(dispatcher);
        const auto before = totals();
        const auto reads  = fixtureReads.load();
        root();
        offReads = fixtureReads.load() - reads;
        NoteShadowRecordEvent(ShadowRecordEvent::Clear);
        UNSCOPED_INFO("with the option off nothing is recorded and no event is noted");
        REQUIRE((totals().records == before.records && nativeShadowRecordEvents.load() == 0));
        remove();
    }
    {
        auto config         = skipConfig();
        config.shadowRecord = true;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        const auto reads = fixtureReads.load();
        root();
        UNSCOPED_INFO("the option reads the shadow once more and nothing else");
        REQUIRE(fixtureReads.load() - reads == offReads + 0x3500 / 4);
        UNSCOPED_INFO("events are noted only while the dispatcher is installed");
        REQUIRE(nativeShadowRecordEvents.load() == 1);
        remove();
        REQUIRE(nativeShadowRecordEvents.load() == 0);
    }

    // The draw is as it was without the option.
    {
        auto config         = skipConfig();
        config.shadowRecord = true;
        ScopedDispatcher dispatcher(config);
        requireSameAbi(NativeDrawHook::IndexedBuffer, kCaller, dispatcher, "native_shadow_record leaves registers and guest memory as without it");
    }
}

// native_shadow_worker posts each root's record to the sequencer's worker, which owns the running copies.
constexpr std::uint32_t kWorkerCaller = 0x8250C768, kIndexObject = 0x6000;

NativeDrawDispatchConfig shadowWorkerConfig(std::uint32_t verify = 1)
{
    auto config               = skipConfig();
    config.sequenced          = true;
    config.shadowRecord       = true;
    config.shadowRecordVerify = verify;
    config.shadowWorker       = true;
    return config;
}

ShadowWorkerCounts workerTotals()
{
    return SnapshotNativeDrawShadowWorkerCounts();
}

// Guest memory whose index object header the roots can read, and one root over it.
struct ShadowWorkerRig
{
    std::vector<std::uint8_t> memory = guestMemory();

    ShadowWorkerRig()
    {
        for (std::uint32_t i = 0; i < kNativeDrawRepeatHeaderBytes; ++i)
            memory[kIndexObject + i] = std::uint8_t(0xA0 + i);
        store(memory.data(), kGraphics + 0x3094, kIndexObject);
    }

    void root(std::uint32_t graphics = kGraphics)
    {
        auto ctx   = entry(kWorkerCaller);
        ctx.r3.u64 = graphics;
        sub_826A39F8(ctx, memory.data());
    }

    void setDirty(std::uint32_t offset, std::uint64_t value)
    {
        store(memory.data(), kGraphics + offset, std::uint32_t(value >> 32));
        store(memory.data(), kGraphics + offset + 4, std::uint32_t(value));
    }

    void bump(std::uint32_t offset)
    {
        store(memory.data(), kGraphics + offset, load(memory.data(), kGraphics + offset) ^ 0x00FF00FFU);
    }

    // A change in one area, with its dirty bit when the area is selected by one. Each dirty bit
    // stays set, so a record built after another thread's change carries it too.
    void mutate(unsigned step)
    {
        switch (step % 7)
        {
            case 0:
                bump(0x780 + 64 * 2 + 4);
                setDirty(0x00, std::uint64_t{ 1 } << (63 - 2));
                break;
            case 1:
                bump(0x1780 + 64 * 10 + 8);
                setDirty(0x08, std::uint64_t{ 1 } << (63 - 10));
                break;
            case 2:
                bump(0x480 + 24 * 5 + 4);
                setDirty(0x18, std::uint64_t{ 1 } << (31 - 5));
                break;
            case 3:
                bump(0x2780 + 8);
                setDirty(0x20, std::uint64_t{ 1 } << 56);
                break;
            case 4:
                bump(0x2820 + 16 + 4);
                setDirty(0x20, (std::uint64_t{ 1 } << 56) | (std::uint64_t{ 1 } << (54 - 1)));
                break;
            case 5:
                bump(0x2900);
                bump(0x3300);
                break;
            default:
                bump(0x30A0);
                bump(0x2E40);
                break;
        }
    }
};

void runShadowWorkerTransport()
{
    DispatchFixtures   fixtures;
    ShadowWorkerRig    rig;
    ScopedDispatcher   dispatcher(shadowWorkerConfig());
    constexpr unsigned kRoots = 21;
    install(dispatcher);
    const auto before = workerTotals();
    rig.root();
    for (unsigned i = 0; i < kRoots; ++i)
    {
        rig.mutate(i);
        rig.root();
    }
    dispatcher.Drain();
    const auto now = workerTotals();
    UNSCOPED_INFO("every record reaches the worker, the first as a keyframe");
    REQUIRE((now.posted == before.posted + kRoots + 1 && now.dropped == before.dropped && now.keyframes == before.keyframes + 1));
    UNSCOPED_INFO("the worker's copy equals the shadow at every compared record");
    REQUIRE((now.verified == before.verified + kRoots && now.mismatchRecords == before.mismatchRecords && now.mismatchWords == before.mismatchWords));
    UNSCOPED_INFO("no delta is skipped or out of sequence");
    REQUIRE((now.skipped == before.skipped && now.outOfSequence == before.outOfSequence));
    UNSCOPED_INFO("the records are auxiliary jobs: the sequencer's own counters stay at zero");
    const auto sequencer = dispatcher.Sequencer();
    REQUIRE((now.auxPosted - before.auxPosted == kRoots + 1 && now.auxMaxDepth >= 1));
    REQUIRE((sequencer.posted == 0 && sequencer.ran == 0 && sequencer.maxDepth == 0 && sequencer.wakes == 0 && sequencer.drains == 0 && sequencer.drainedJobs == 0 && sequencer.drainNanoseconds == 0 && sequencer.fullNanoseconds == 0));
    remove();
}

void runShadowWorkerMismatch()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    ScopedDispatcher dispatcher(shadowWorkerConfig());
    install(dispatcher);
    rig.root();
    rig.root();
    dispatcher.Drain();
    auto before = workerTotals();
    // Pixel group 10 changed with no bit: the miss the compare exists to find.
    rig.bump(0x1780 + 64 * 10 + 8);
    rig.root();
    dispatcher.Drain();
    auto       now     = workerTotals();
    const auto psFloat = static_cast<std::size_t>(ShadowArea::PixelFloat);
    UNSCOPED_INFO("a change without its bit is reported in its area");
    REQUIRE((now.mismatchRecords == before.mismatchRecords + 1 && now.mismatchWords == before.mismatchWords + 1 && now.areaWords[psFloat] == before.areaWords[psFloat] + 1));
    before = now;
    rig.root();
    dispatcher.Drain();
    now = workerTotals();
    UNSCOPED_INFO("the record after a mismatch is a keyframe, which is not compared");
    REQUIRE((now.keyframes == before.keyframes + 1 && now.verified == before.verified && now.mismatchRecords == before.mismatchRecords));
    before = now;
    rig.root();
    dispatcher.Drain();
    now = workerTotals();
    UNSCOPED_INFO("the miss does not repeat");
    REQUIRE((now.verified == before.verified + 1 && now.mismatchRecords == before.mismatchRecords && now.keyframes == before.keyframes));
    remove();
}

void runShadowWorkerRefusedPost()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    ScopedDispatcher dispatcher(shadowWorkerConfig());
    install(dispatcher);
    const auto before = workerTotals();
    rig.root();
    rig.mutate(0);
    detail::RefuseShadowWorkerPostsForTest(1);
    rig.root();
    rig.mutate(1);
    rig.root();
    rig.mutate(2);
    rig.root();
    dispatcher.Drain();
    detail::RefuseShadowWorkerPostsForTest(0);
    const auto now = workerTotals();
    UNSCOPED_INFO("a refused post is counted and queues nothing");
    REQUIRE((now.posted == before.posted + 3 && now.dropped == before.dropped + 1));
    UNSCOPED_INFO("the record after it is a keyframe, which the worker counts as a gap and takes anyway");
    REQUIRE((now.keyframes == before.keyframes + 2 && now.skipped == before.skipped && now.outOfSequence == before.outOfSequence + 1));
    UNSCOPED_INFO("the record after the keyframe is compared and the copy still equals the shadow");
    REQUIRE((now.verified == before.verified + 1 && now.mismatchRecords == before.mismatchRecords));
    remove();
}

void runShadowWorkerThreads()
{
    DispatchFixtures      fixtures;
    ShadowWorkerRig       rig;
    ScopedDispatcher      dispatcher(shadowWorkerConfig());
    std::binary_semaphore turnA{ 1 }, turnB{ 0 };
    constexpr unsigned    kTurns = 5;
    install(dispatcher);
    const auto before = workerTotals();
    // The threads take turns on one device, so a copy shared between them would see the other's sequence.
    std::thread a([&]
                  {
                      for (unsigned i = 0; i < kTurns; ++i)
                      {
                          turnA.acquire();
                          rig.mutate(2 * i);
                          rig.root();
                          turnB.release();
                      }
                  });
    std::thread b([&]
                  {
                      for (unsigned i = 0; i < kTurns; ++i)
                      {
                          turnB.acquire();
                          rig.mutate(2 * i + 1);
                          rig.root();
                          turnA.release();
                      }
                  });
    a.join();
    b.join();
    dispatcher.Drain();
    const auto now = workerTotals();
    UNSCOPED_INFO("each thread's first record is its own keyframe");
    REQUIRE((now.posted == before.posted + 2 * kTurns && now.keyframes == before.keyframes + 2));
    UNSCOPED_INFO("each thread's copy follows its own sequence and equals the shadow");
    REQUIRE((now.skipped == before.skipped && now.outOfSequence == before.outOfSequence && now.verified == before.verified + 2 * kTurns - 2 && now.mismatchRecords == before.mismatchRecords));
    remove();
}

// What the guest thread notes at each root, and what the worker's lookup returns and was asked.
struct IdentifyScript
{
    struct Asked
    {
        NativeDrawHook               hook;
        std::uint32_t                caller;
        std::array<std::uint32_t, 5> arguments;
        std::vector<std::uint8_t>    shadow, header;
        std::uint64_t                cache, serial;
    };

    std::mutex                          mutex;
    std::vector<NativeDrawRepeatAnswer> guest, worker;
    // The serial the guest matched in each row the worker is asked about.
    std::vector<std::uint64_t> guestSerials;
    std::size_t                guestNext = 0, workerNext = 0;
    std::vector<Asked>         asked;
};

void runShadowWorkerIdentify()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    auto             script = std::make_shared<IdentifyScript>();
    auto             config = shadowWorkerConfig();
    config.began            = [script](const NativeDrawSubmission&)
    {
        std::lock_guard lock(script->mutex);
        if (nativeDrawRepeatSlot.wanted && script->guestNext < script->guest.size())
            nativeDrawRepeatSlot.answer = script->guest[script->guestNext++];
    };
    config.shadowIdentify = [script](const NativeDrawRepeatQuery& query)
    {
        std::lock_guard lock(script->mutex);
        script->asked.push_back({ query.hook, query.caller, query.arguments, { query.shadow.begin(), query.shadow.end() }, { query.header.begin(), query.header.end() }, query.cache, query.serial });
        return script->workerNext < script->worker.size() ? script->worker[script->workerNext++] : NativeDrawRepeatAnswer{};
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);

    using Outcome = NativeDrawRepeatOutcome;
    using Held    = NativeDrawRepeatHeld;
    // The guest's lookup saw the table at `version` with its next entry numbered 6, in cache 9;
    // `held` is the worker's finding for the entry the guest matched.
    const auto answer = [](Outcome outcome, std::uint64_t hash, std::uint64_t serial, std::uint64_t version, Held held = Held::NotAsked)
    {
        NativeDrawRepeatAnswer note;
        note.outcome    = outcome;
        note.held       = held;
        note.hash       = hash;
        note.serial     = serial;
        note.version    = version;
        note.nextSerial = 6;
        note.cache      = 9;
        return note;
    };

    // One root per row: the answer the guest thread notes and the one the worker's lookup returns.
    struct Row
    {
        NativeDrawRepeatAnswer                guest;
        std::optional<NativeDrawRepeatAnswer> worker;
    };

    const std::vector<Row> rows{
        // The guest matched entry 5: the worker finds it, or not, in its own bucket.
        { answer(Outcome::Matched, 0x11, 5, 3), answer(Outcome::Matched, 0x11, 5, 3, Held::Matches) }, // the same entry
        { answer(Outcome::Matched, 0x12, 5, 3), answer(Outcome::Matched, 0x12, 6, 3, Held::Matches) }, // reordered: another entry is first
        { answer(Outcome::Matched, 0x13, 5, 3), answer(Outcome::NoEntry, 0x13, 0, 3, Held::Differs) }, // there, and no longer matching
        { answer(Outcome::Matched, 0x14, 5, 3), answer(Outcome::NoEntry, 0x14, 0, 3, Held::Absent) },  // evicted
        { answer(Outcome::Matched, 0x15, 5, 3), answer(Outcome::NoBucket, 0x15, 0, 3, Held::Absent) }, // evicted with its bucket
        // The guest matched none.
        { answer(Outcome::NoEntry, 0x16, 0, 3), answer(Outcome::NoBucket, 0x16, 0, 3) },               // no entry on both sides
        { answer(Outcome::NoBucket, 0x17, 0, 3), answer(Outcome::Matched, 0x17, 7, 3) },               // filed after the lookup
        { answer(Outcome::NoBucket, 0x18, 0, 3), answer(Outcome::Matched, 0x18, 6, 3) },               // the first filed after it
        { answer(Outcome::NoBucket, 0x19, 0, 3), answer(Outcome::Matched, 0x19, 3, 3) },               // older, the table unchanged
        { answer(Outcome::NoBucket, 0x1A, 0, 3), answer(Outcome::Matched, 0x1A, 3, 4) },               // older, the table changed
        { answer(Outcome::Matched, 0x1B, 5, 3), answer(Outcome::Matched, 0x1C, 5, 3, Held::Matches) }, // another key
        { answer(Outcome::NoEntry, 0x1D, 0, 3), answer(Outcome::Ineligible, 0, 0, 0) },                // the worker made no key
        { answer(Outcome::Matched, 0x1E, 5, 3), answer(Outcome::Busy, 0x1E, 0, 0) },                   // the table was in use
        { answer(Outcome::Matched, 0x1F, 5, 3), answer(Outcome::Busy, 0x20, 0, 0) },                   // in use, and another key
        { answer(Outcome::Matched, 0x21, 5, 3), answer(Outcome::Unavailable, 0x21, 0, 0) },            // the cache is gone or its table off
        { answer(Outcome::Matched, 0x22, 5, 3), answer(Outcome::Unavailable, 0x23, 0, 0) },            // gone, and another key
        { answer(Outcome::NotScene, 0, 0, 0), std::nullopt },                                          // no key, so nothing to repeat
        { answer(Outcome::Ineligible, 0, 0, 3), std::nullopt },
        { {}, std::nullopt }, // no answer noted
    };
    for (const auto& row : rows)
    {
        script->guest.push_back(row.guest);
        if (row.worker)
        {
            script->worker.push_back(*row.worker);
            script->guestSerials.push_back(row.guest.serial);
        }
    }
    script->guest.push_back(answer(Outcome::Matched, 0x24, 5, 3)); // for the root whose header is unreadable

    const auto                             before = workerTotals();
    std::vector<std::vector<std::uint8_t>> entered;
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        entered.push_back(rig.memory);
        rig.root();
        rig.bump(0x3200);
        dispatcher.Drain();
    }
    // A keyed answer whose index header cannot be read leaves nothing to repeat.
    store(rig.memory.data(), kGraphics + 0x3094, 0);
    rig.root();
    dispatcher.Drain();
    const auto now = workerTotals();

    UNSCOPED_INFO("the worker repeats the lookup for each keyed answer that has a header");
    REQUIRE((now.identified - before.identified == 16 && script->asked.size() == 16));
    UNSCOPED_INFO("equal hashes decide the key, whatever became of the lookup");
    REQUIRE((now.keySame - before.keySame == 12 && now.keyDiff - before.keyDiff == 4));
    UNSCOPED_INFO("the entry the guest matched is still there, or none on both sides, whatever the bucket's order");
    REQUIRE(now.entrySame - before.entrySame == 3);
    UNSCOPED_INFO("an evicted entry, or one filed after the lookup, is moved");
    REQUIRE(now.entryMoved - before.entryMoved == 5);
    UNSCOPED_INFO("an entry that no longer matches, or an older one in an unchanged table, is a defect");
    REQUIRE(now.entryDiff - before.entryDiff == 2);
    UNSCOPED_INFO("a table in use or unavailable compares no entries, and counts with a key difference too");
    REQUIRE((now.busy - before.busy == 2 && now.unavailable - before.unavailable == 2));
    UNSCOPED_INFO("a keyed answer without a header is counted");
    REQUIRE(now.noHeader - before.noHeader == 1);
    UNSCOPED_INFO("each root took its own answer");
    REQUIRE(script->guestNext == rows.size() + 1);
    for (std::size_t i = 0; i < script->asked.size(); ++i)
    {
        const auto& asked = script->asked[i];
        UNSCOPED_INFO("the query names the call, its arguments and the guest's cache");
        REQUIRE((asked.hook == NativeDrawHook::IndexedBuffer && asked.caller == kWorkerCaller && asked.arguments == std::array<std::uint32_t, 5>{ kGraphics, 4, 0, 3, 6 } && asked.cache == 9));
        UNSCOPED_INFO("the query names the entry the guest matched");
        REQUIRE(asked.serial == script->guestSerials[i]);
        UNSCOPED_INFO("the header is the index object's first 32 bytes");
        REQUIRE((asked.header.size() == kNativeDrawRepeatHeaderBytes && std::equal(asked.header.begin(), asked.header.end(), rig.memory.begin() + kIndexObject)));
        UNSCOPED_INFO("the shadow is the device's, as it was when the root entered");
        REQUIRE((asked.shadow.size() == kShadowBytes && std::equal(asked.shadow.begin(), asked.shadow.end(), entered[i].begin() + kGraphics)));
    }
    remove();
}

void runShadowWorkerRootEnds()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    ScopedDispatcher dispatcher(shadowWorkerConfig());
    install(dispatcher);
    const auto before = workerTotals();
    unsigned   roots  = 0;

    // Each hook, to a normal end; the held lowerer's commit ends it.
    struct Hooked
    {
        NativeDrawHook hook;
        std::uint32_t  caller;
    };

    for (const auto& [hook, caller] : { Hooked{ NativeDrawHook::IndexedBuffer, 0x8250C768 }, Hooked{ NativeDrawHook::IndexedUp, 0x82303E90 }, Hooked{ NativeDrawHook::NonindexedUp, 0x82304258 }, Hooked{ NativeDrawHook::IndexedUpLowerer, 0x82510BFC }, Hooked{ NativeDrawHook::NonindexedSink, 0x8250E94C }, Hooked{ NativeDrawHook::AutomaticIndex, 0x82300000 } })
    {
        auto ctx = entry(caller);
        wrapper(hook)(ctx, rig.memory.data());
        if (NativeDrawDefersToCommit(hook, caller))
            commit(rig.memory.data());
        ++roots;
    }
    // A root whose Original unwinds.
    originalThrows = true;
    try
    {
        auto ctx = entry(0x82303E90);
        sub_826A3568(ctx, rig.memory.data());
    }
    catch (const std::runtime_error&)
    {
    }
    originalThrows = false;
    ++roots;
    // A held lowerer that is never committed ends at the thread's next root.
    {
        auto ctx = entry(0x82510BFC);
        sub_826A3048(ctx, rig.memory.data());
        ++roots;
    }
    rig.root();
    ++roots;
    // A lowerer whose allocation fails is discarded.
    lowererFails = true;
    {
        auto ctx = entry(0x82510BFC);
        sub_826A3048(ctx, rig.memory.data());
        ++roots;
    }
    lowererFails = false;
    rig.root();
    ++roots;
    // A thread that exits holding a lowerer leaves its root to the removal.
    std::thread(
        [&]
        {
            auto ctx = entry(0x82510BFC);
            sub_826A3048(ctx, rig.memory.data());
        })
        .join();
    ++roots;
    remove();
    dispatcher.Drain();
    const auto now = workerTotals();
    UNSCOPED_INFO("each root, whatever its end, posts its record once, but the orphan a removal concludes after the withdrawal posts nothing");
    REQUIRE((now.posted - before.posted == roots - 1 && now.dropped - before.dropped == 1));
    UNSCOPED_INFO("no job was queued for it, so the removal's drain covered every one");
    REQUIRE(now.auxPosted - before.auxPosted == roots - 1);
    UNSCOPED_INFO("and the worker applies them all in order");
    REQUIRE((now.skipped == before.skipped && now.outOfSequence == before.outOfSequence));
}

void runShadowWorkerOff()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    const auto       before = workerTotals();
    {
        // The option without the record does nothing.
        auto config         = shadowWorkerConfig();
        config.shadowRecord = false;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        rig.root();
        rig.root();
        dispatcher.Drain();
        UNSCOPED_INFO("without native_shadow_record nothing is posted");
        REQUIRE(workerTotals().posted == before.posted);
        remove();
    }
    {
        // The record without the worker runs on the guest thread, as before.
        auto config         = shadowWorkerConfig();
        config.shadowWorker = false;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        const auto record = SnapshotNativeDrawShadowRecordCounts();
        rig.root();
        rig.root();
        dispatcher.Drain();
        const auto now = SnapshotNativeDrawShadowRecordCounts();
        UNSCOPED_INFO("without native_shadow_worker the guest thread applies and compares");
        REQUIRE((workerTotals().posted == before.posted && now.records == record.records + 2 && now.verified == record.verified + 1));
        remove();
    }
    {
        // The worker needs a sequencer; without one the record runs on the guest thread.
        auto config      = shadowWorkerConfig();
        config.sequenced = false;
        ScopedDispatcher dispatcher(config);
        install(dispatcher);
        const auto record = SnapshotNativeDrawShadowRecordCounts();
        rig.root();
        rig.root();
        const auto now = SnapshotNativeDrawShadowRecordCounts();
        UNSCOPED_INFO("without a sequencer the guest thread applies and compares");
        REQUIRE((workerTotals().posted == before.posted && now.records == record.records + 2 && now.verified == record.verified + 1));
        remove();
    }
    {
        ScopedDispatcher dispatcher(shadowWorkerConfig());
        requireSameAbi(NativeDrawHook::IndexedBuffer, kWorkerCaller, dispatcher, "native_shadow_worker leaves registers and guest memory as without it");
    }
}

// A record still queued when the dispatcher goes is applied against live state before it does.
void runShadowWorkerShutdown()
{
    DispatchFixtures  fixtures;
    ShadowWorkerRig   rig;
    std::latch        gate(1);
    std::atomic<bool> armed{ false };
    std::atomic<int>  identified{ 0 };
    const auto        before = workerTotals();
    // Releases the held worker shortly after the checks, or after a bound if they never finish.
    std::thread releaser(
        [&]
        {
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            while (!armed && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
            std::this_thread::sleep_for(20ms);
            gate.count_down();
        });
    {
        auto config             = shadowWorkerConfig();
        config.sequencerStarted = [&]
        {
            gate.wait();
        };
        config.began = [](const NativeDrawSubmission&)
        {
            if (nativeDrawRepeatSlot.wanted)
            {
                nativeDrawRepeatSlot.answer.outcome = NativeDrawRepeatOutcome::NoBucket;
                nativeDrawRepeatSlot.answer.hash    = 1;
            }
        };
        config.shadowIdentify = [&](const NativeDrawRepeatQuery&)
        {
            ++identified;
            NativeDrawRepeatAnswer answer;
            answer.outcome = NativeDrawRepeatOutcome::NoBucket;
            answer.hash    = 1;
            return answer;
        };
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        rig.root();
        CHECK(workerTotals().posted == before.posted + 1);
        CHECK(identified == 0);
        armed = true;
        // The withdrawal and the destructor wait for the worker, which runs the queued record first.
    }
    releaser.join();
    UNSCOPED_INFO("the queued record ran before the dispatcher's state went");
    REQUIRE((identified == 1 && workerTotals().identified == before.identified + 1));
}

// A sampled record whose copy mismatched is not identified from the copy that took its snapshot.
void runShadowWorkerSkipsMismatch()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    std::atomic<int> asked{ 0 };
    auto             config = shadowWorkerConfig();
    config.began            = [](const NativeDrawSubmission&)
    {
        if (nativeDrawRepeatSlot.wanted)
        {
            nativeDrawRepeatSlot.answer.outcome = NativeDrawRepeatOutcome::NoBucket;
            nativeDrawRepeatSlot.answer.hash    = 1;
        }
    };
    config.shadowIdentify = [&](const NativeDrawRepeatQuery&)
    {
        ++asked;
        NativeDrawRepeatAnswer answer;
        answer.outcome = NativeDrawRepeatOutcome::NoBucket;
        answer.hash    = 1;
        return answer;
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    rig.root();
    rig.root();
    dispatcher.Drain();
    const auto before = workerTotals();
    const int  asks   = asked;
    rig.bump(0x1780 + 64 * 10 + 8);
    rig.root();
    dispatcher.Drain();
    const auto now = workerTotals();
    UNSCOPED_INFO("the record whose copy mismatched is counted and not identified");
    REQUIRE((now.mismatchRecords == before.mismatchRecords + 1 && now.identifySkipped == before.identifySkipped + 1 && now.identified == before.identified && asked == asks));
    rig.root();
    rig.root();
    dispatcher.Drain();
    UNSCOPED_INFO("the keyframe after it and the delta after that are identified again");
    REQUIRE((workerTotals().identified == before.identified + 2 && workerTotals().identifySkipped == before.identifySkipped + 1));
    remove();
}

// A thread that exits leaves its number behind; a later thread never takes its copy.
void runShadowWorkerThreadNumbers()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    ScopedDispatcher dispatcher(shadowWorkerConfig());
    install(dispatcher);
    const auto         before   = workerTotals();
    constexpr unsigned kThreads = 8;
    for (unsigned i = 0; i < kThreads; ++i)
    {
        std::thread(
            [&]
            {
                rig.root();
                rig.root();
            })
            .join();
        dispatcher.Drain();
    }
    const auto now = workerTotals();
    UNSCOPED_INFO("each thread starts its own chain with a keyframe, whatever id the system gives it");
    REQUIRE((now.posted - before.posted == 2 * kThreads && now.keyframes - before.keyframes == kThreads));
    REQUIRE((now.outOfSequence == before.outOfSequence && now.skipped == before.skipped && now.mismatchRecords == before.mismatchRecords && now.verified - before.verified == kThreads));
    remove();
}

// Roots deferred to the sequencer look up on the worker, so the guest thread has no answer for them.
void runShadowWorkerDeferred()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    std::atomic<int> asked{ 0 };
    auto             config = shadowWorkerConfig();
    config.defer            = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
    {
        return std::make_shared<int>(7);
    };
    config.shadowIdentify = [&](const NativeDrawRepeatQuery&)
    {
        ++asked;
        return NativeDrawRepeatAnswer{};
    };
    ScopedDispatcher dispatcher(std::move(config));
    install(dispatcher);
    const auto before = workerTotals();
    rig.root();
    rig.root();
    rig.root();
    dispatcher.Drain();
    const auto now = workerTotals();
    UNSCOPED_INFO("each deferred root is counted, and none is identified");
    REQUIRE((now.deferred - before.deferred == 3 && now.identified == before.identified && asked == 0 && now.posted - before.posted == 3));
    remove();
}

// The sequencer's own counters and limit do not see the records, and a queue holding half its capacity refuses them.
void runShadowWorkerAuxiliary()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    std::latch       gate(1);
    auto             config  = shadowWorkerConfig();
    config.sequencerCapacity = 4;
    config.sequencerStarted  = [&]
    {
        gate.wait();
    };
    config.defer = [](const NativeDrawSubmission&) -> std::shared_ptr<const void>
    {
        return std::make_shared<int>(7);
    };
    ScopedDispatcher dispatcher(std::move(config));

    // Declared after the dispatcher, so a failed check releases the held worker before it is destroyed.
    struct Release
    {
        std::latch& gate;

        ~Release()
        {
            if (!gate.try_wait())
                gate.count_down();
        }
    } release{ gate };

    install(dispatcher);
    const auto before = workerTotals();
    // Four deferred roots fill the queue's four slots with their verdicts; the worker is held.
    for (int i = 0; i < 4; ++i)
        rig.root();
    const auto held = workerTotals();
    UNSCOPED_INFO("the first record fits under half the capacity and the others are refused, never blocking a verdict");
    CHECK((held.auxPosted - before.auxPosted == 1 && held.posted - before.posted == 1 && held.dropped - before.dropped == 3));
    gate.count_down();
    dispatcher.Drain();
    const auto sequencer = dispatcher.Sequencer();
    UNSCOPED_INFO("the sequencer counts the four verdicts and none of the record");
    REQUIRE((sequencer.posted == 4 && sequencer.ran == 4 && sequencer.maxDepth == 4));
    remove();
}

// Only a sampled record keeps a snapshot, and the records between them still carry the copy right.
void runShadowWorkerSampling()
{
    DispatchFixtures fixtures;

    // The roots, the records compared and the records timed, by the sampling interval; records are
    // numbered from 0, the first a keyframe, and one in 64 is timed unless it is compared or a keyframe.
    struct Run
    {
        std::uint32_t verify;
        unsigned      roots, compared, timed;
    };

    for (const auto& run : { Run{ 3, 130, 43, 1 }, Run{ 0, 70, 0, 1 }, Run{ 1, 70, 69, 0 } })
    {
        ShadowWorkerRig  rig;
        ScopedDispatcher dispatcher(shadowWorkerConfig(run.verify));
        install(dispatcher);
        const auto before = workerTotals();
        for (unsigned i = 0; i < run.roots; ++i)
        {
            rig.mutate(i);
            rig.root();
        }
        dispatcher.Drain();
        const auto now = workerTotals();
        UNSCOPED_INFO("every record reaches the worker");
        REQUIRE((now.posted - before.posted == run.roots && now.dropped == before.dropped && now.keyframes - before.keyframes == 1));
        UNSCOPED_INFO("the sampled records equal the copy the records between them built");
        REQUIRE((now.verified - before.verified == run.compared && now.mismatchRecords == before.mismatchRecords && now.skipped == before.skipped && now.outOfSequence == before.outOfSequence));
        UNSCOPED_INFO("a timed record is neither a keyframe nor a compared one, and both parts count it");
        REQUIRE((now.guestBuildSamples - before.guestBuildSamples == run.timed && now.guestPostSamples - before.guestPostSamples == run.timed));
        remove();
    }
}

// A device whose shadow cannot be read is counted, posts no record, and leaves the next one to a keyframe.
void runShadowWorkerUnreadable()
{
    DispatchFixtures fixtures;
    ShadowWorkerRig  rig;
    ScopedDispatcher dispatcher(shadowWorkerConfig());
    install(dispatcher);
    rig.root();
    dispatcher.Drain();
    const auto before = workerTotals();
    const auto record = SnapshotNativeDrawShadowRecordCounts();
    rig.root(kGuestBytes - 0x100);
    rig.root(kGuestBytes - 0x100);
    rig.root();
    dispatcher.Drain();
    const auto now = workerTotals();
    UNSCOPED_INFO("each unreadable shadow is counted by the shadow record and posts nothing");
    REQUIRE((SnapshotNativeDrawShadowRecordCounts().unreadable == record.unreadable + 2 && now.posted == before.posted + 1 && now.dropped == before.dropped));
    UNSCOPED_INFO("the readable device's chain goes on from its own record");
    REQUIRE((now.keyframes == before.keyframes && now.skipped == before.skipped && now.outOfSequence == before.outOfSequence));
    remove();
}

// With a spin length a drain looks without the mutex, and it still waits for a running record.
void runShadowWorkerSpinDrain()
{
    DispatchFixtures  fixtures;
    ShadowWorkerRig   rig;
    std::latch        gate(1);
    std::atomic<bool> inside{ false }, finished{ false }, drained{ false };
    auto              config         = shadowWorkerConfig();
    config.sequencerSpinMicroseconds = 20'000;
    config.began                     = [](const NativeDrawSubmission&)
    {
        if (nativeDrawRepeatSlot.wanted)
        {
            nativeDrawRepeatSlot.answer.outcome = NativeDrawRepeatOutcome::NoBucket;
            nativeDrawRepeatSlot.answer.hash    = 1;
        }
    };
    config.shadowIdentify = [&](const NativeDrawRepeatQuery&)
    {
        inside = true;
        gate.wait();
        finished = true;
        NativeDrawRepeatAnswer answer;
        answer.outcome = NativeDrawRepeatOutcome::NoBucket;
        answer.hash    = 1;
        return answer;
    };
    ScopedDispatcher dispatcher(std::move(config));

    struct Release
    {
        std::latch& gate;

        ~Release()
        {
            if (!gate.try_wait())
                gate.count_down();
        }
    } release{ gate };

    install(dispatcher);
    rig.root();
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!inside && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    REQUIRE(inside);
    std::thread drainer(
        [&]
        {
            dispatcher.Drain();
            drained = true;
        });
    std::this_thread::sleep_for(100ms);
    UNSCOPED_INFO("a drain does not return while the record runs, whatever the spin length");
    CHECK(!drained);
    gate.count_down();
    drainer.join();
    UNSCOPED_INFO("it returned after the record finished");
    REQUIRE((finished && drained));
    remove();
}

// Existing fixtures re-run with census sequencers and the hooks counting: they still pass, and the
// consume fixture's fetch-miss replays reach the patch_replay class.
void testDrainCensusFixtures()
{
    CensusScope scope(true);
    testSequencer();
    testSplitWorker();
    testHeldLowerer();
    testConsumeIndexedBuffer();
    const auto    window = TakeDrainCensus();
    std::uint64_t draws  = 0;
    for (const auto count : window.draws)
        draws += count;
    UNSCOPED_INFO("the fixtures issued draws the census counted, and replayed at least one fetch miss");
    REQUIRE((draws > 0 && censusEvents(window, DrainCensusClass::PatchReplay) >= 1));
    requireCensusBuckets(window);
}

// Shadow records reach the worker as auxiliary jobs, which the census leaves out of the backlog: a
// window with only those finds no job at its event, and its low bound stays within its high one.
void testDrainCensusAuxOnly()
{
    CensusScope        scope(true);
    ShadowWorkerRig    rig;
    ScopedDispatcher   dispatcher(shadowWorkerConfig());
    constexpr unsigned kRoots = 8;
    install(dispatcher);
    const auto before = workerTotals();
    for (unsigned i = 0; i < kRoots; ++i)
    {
        rig.mutate(i);
        rig.root();
    }
    // As the lock hook files it.
    NoteDrainCensusEvent(DrainCensusClass::Lock);
    dispatcher.Drain();
    const auto window = TakeDrainCensus();
    const auto now    = workerTotals();
    UNSCOPED_INFO("the roots posted auxiliary records and nothing else");
    REQUIRE((now.posted > before.posted && window.workerPosted == 0 && window.workerJobs == 0));
    const auto& lock = window.classes[std::size_t(DrainCensusClass::Lock)][0];
    UNSCOPED_INFO("the lock found no job, and held the draws since the census began");
    REQUIRE((lock.events == 1 && lock.jobsSum == 0 && lock.pendingSum == 0 && lock.heldSum == kRoots && lock.sinceEvent == kRoots));
    requireCensusBuckets(window);
    const auto line = FormatDrainCensus(window, 1);
    UNSCOPED_INFO("the line: " + line);
    REQUIRE((censusValue(line, "low_ms_per_swap") == 0.0 && censusValue(line, "high_ms_per_swap") > 0.0));
}

void step(const char* name, void (*run)())
{
    std::cerr << "native_draw_dispatch: " << name << std::endl;
    run();
}

class TerminateReport
{
public:
    TerminateReport()
    : previous_(std::set_terminate(report))
    {
    }

    ~TerminateReport()
    {
        std::set_terminate(previous_);
    }

private:
    static void report()
    {
        try
        {
            if (const auto active = std::current_exception())
                std::rethrow_exception(active);
            std::cerr << "native_draw_dispatch: terminate without an exception" << std::endl;
        }
        catch (const std::exception& error)
        {
            std::cerr << "native_draw_dispatch: terminate on " << error.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "native_draw_dispatch: terminate on an unknown exception" << std::endl;
        }
        std::abort();
    }

    std::terminate_handler previous_;
};

void runDispatch()
{
    DispatchFixtures fixtures;
    TerminateReport  report;
    UNSCOPED_INFO("only the six draw entries are dispatched");
    REQUIRE((FindNativeDrawHook(0x826A3048) == NativeDrawHook::IndexedUpLowerer && !FindNativeDrawHook(0x826AD150)));
    step("testRouteCensus", testRouteCensus);
    step("testNormalizationAndAbi", testNormalizationAndAbi);
    step("testFailurePropagation", testFailurePropagation);
    step("testNestingMismatch", testNestingMismatch);
    step("testStrictMode", testStrictMode);
    step("testSequencer", testSequencer);
    step("testSplitWorker", testSplitWorker);
    step("testInlineFrame", testInlineFrame);
    step("testSequencerRemoval", testSequencerRemoval);
    step("testSequencerSpin", testSequencerSpin);
    step("testSequencerDrainProgress", testSequencerDrainProgress);
    step("testSequencerDrainPoll", testSequencerDrainPoll);
    step("testSequencerDrainStats", testSequencerDrainStats);
    step("testThreads", testThreads);
    step("testRemovalWaitsForInFlight", testRemovalWaitsForInFlight);
    step("testStaleRoot", testStaleRoot);
    step("testRemoveFromCallback", testRemoveFromCallback);
    step("testExitingThreadReleasesStaleRoot", testExitingThreadReleasesStaleRoot);
    step("testHeldLowerer", testHeldLowerer);
    step("testDrawDirtyReplay", testDrawDirtyReplay);
    step("testDrawDirtyPreflight", testDrawDirtyPreflight);
    step("testUserPointerReservationCauses", testUserPointerReservationCauses);
    step("testDrawDirtyRetainedReaders", testDrawDirtyRetainedReaders);
    step("testDrawDirtyLaterOriginal", testDrawDirtyLaterOriginal);
    step("testConsumeIndexedBuffer", testConsumeIndexedBuffer);
    step("testConsumeUserPointer", testConsumeUserPointer);
    step("testConsumesWaitForPublishedStubs", testConsumesWaitForPublishedStubs);
    step("testConsumeLowerer", testConsumeLowerer);
    step("testConsumedChildNote", testConsumedChildNote);
    step("testTileListShape", testTileListShape);
    step("testSceneParser", testSceneParser);
}

} // namespace

// Lane draws that join one ledger draw run, finished through the dispatcher's own hit lifecycle: the
// worker's verdicts, an unwound root, the inline finish of a hit the queue had no room for, and a ledger
// reset with hits in flight. The ledger callbacks are the application's: each hit's handle goes to FinishDraw
// when it is recorded and to AbandonDraw when it is let go.
void testDrawRunHitLifecycle()
{
    using rerevved::gpu::completion::CompletionLedger;
    using rerevved::gpu::completion::LedgerConfig;
    using rerevved::gpu::completion::LedgerFailure;

    struct RunSink final : rerevved::gpu::completion::IGuestProgressSink
    {
        bool WritePhysical(std::uint32_t, std::uint32_t) override
        {
            return true;
        }

        std::optional<std::uint32_t> ReadPhysical(std::uint32_t) override
        {
            return 0;
        }

        rerevved::gpu::completion::InterruptResult RaiseCallbackInterrupt(std::uint32_t) override
        {
            return rerevved::gpu::completion::InterruptResult::Raised;
        }
    };

    struct RunDraws final : rerevved::gpu::completion::IDrawCompletion
    {
        rerevved::gpu::completion::DrawFlush FlushThrough(std::uint64_t) override
        {
            return { 1, false, {} };
        }

        std::uint64_t Completed() const override
        {
            return 0;
        }
    };

    struct Rig
    {
        RunSink                           sink;
        RunDraws                          draws;
        std::mutex                        mutex;
        std::vector<std::string>          failures;
        std::unique_ptr<CompletionLedger> ledger;
        std::thread::id                   guest = std::this_thread::get_id();
        std::atomic<unsigned>             recordedOnWorker{ 0 }, recordedInline{ 0 }, abandoned{ 0 };

        Rig()
        {
            ledger = std::make_unique<CompletionLedger>(LedgerConfig{ .mode   = NativeDrawMode::Strict,
                                                                      .sink   = &sink,
                                                                      .draws  = &draws,
                                                                      .failed = [this](const LedgerFailure& failure)
                                                                      {
                                                                          std::lock_guard lock(mutex);
                                                                          failures.push_back(failure.detail);
                                                                      },
                                                                      .reservedDrawSlot = true });
            ledger->BeginRingEpoch();
            ledger->RegisterWriteback(0x1FC9C000 + rerevved::gpu::completion::kReadPointerOffset);
        }

        std::vector<std::string> Failures()
        {
            std::lock_guard lock(mutex);
            return failures;
        }

        bool OwesRunVerdicts()
        {
            return ledger->Snapshot().oldestRecord.find("run draw verdicts") != std::string::npos;
        }
    };

    // The first hit holds the worker until released.
    struct Hold
    {
        std::latch            entered{ 1 };
        std::binary_semaphore release{ 0 };
        std::atomic<unsigned> began{ 0 };
    };

    constexpr std::uint32_t kCaller = 0x8250C768;

    struct Runs
    {
        Runs()
        {
            SetSceneLaneDrawRuns(true);
        }

        ~Runs()
        {
            SetSceneLaneDrawRuns(false);
        }
    } runs;

    auto       memory = guestMemory();
    const auto start  = [&](Rig& rig, std::size_t capacity, const std::shared_ptr<Hold>& hold)
    {
        auto config              = skipConfig();
        config.splitWorker       = true;
        config.write             = writeFixture;
        config.writable          = writableFixture;
        config.sequencerCapacity = capacity;
        // Every draw is admitted: a strict ledger fails a session that is refused a verdict.
        config.admit = [](const NativeDrawSubmission&)
        {
            return std::optional<NativeDrawReason>{};
        };
        config.hitBegan = [hold](const NativeDrawSubmission&, NativeDrawHit&)
        {
            if (hold && hold->began.fetch_add(1) == 0)
            {
                hold->entered.count_down();
                hold->release.acquire();
            }
        };
        config.hitRecorded = [&rig](const NativeDrawSubmission& submission, NativeDrawHit& hit, std::optional<NativeDrawReason> verdict)
        {
            // The production hitRecorded, with app.cpp's record step: it counts every hit as the frame
            // assembler's Recorded does, then settles the hit's draw by its handle.
            RecordNativeDrawHit(submission, hit, verdict, [&rig](const NativeDrawSubmission& recorded, std::optional<NativeDrawReason> reason, const std::optional<CompletionLedger::DetachedDraw>& detached, bool)
                                {
                                    (std::this_thread::get_id() == rig.guest ? rig.recordedInline : rig.recordedOnWorker).fetch_add(1);
                                    if (detached)
                                        rig.ledger->FinishDraw(*detached, recorded.sequence, recorded.hook, recorded.caller, reason);
                                });
        };
        config.hitAbandoned = [&rig](const NativeDrawSubmission&, NativeDrawHit& hit)
        {
            if (!hit.ledger.open)
                return;
            rig.abandoned.fetch_add(1);
            rig.ledger->AbandonDraw({ hit.ledger.span, hit.ledger.index });
        };
        return std::make_unique<ScopedDispatcher>(std::move(config));
    };
    // One lane root on this thread: the hit, the lane's ledger begin, and the root's end. True when the
    // root's end posted the hit to the worker.
    const auto laneRoot = [&](Rig& rig, bool unwind)
    {
        auto            ctx = entry(kCaller);
        NativeDrawToken token;
        REQUIRE(OpenNativeLaneRoot(ctx, memory.data(), token) == NativeLaneOpen::Opened);
        NoteNativeLaneTaken();
        const auto posted = NativeDrawSplitSnapshot().posted;
        try
        {
            const NativeDrawScope scope(NativeDrawScope::Adopt{}, token, ctx);
            static_cast<void>(StageNativeDrawHit());
            PublishNativeDrawHit();
            const auto& submission = NativeLaneSubmission();
            BeginLaneDrawLedger(*rig.ledger, submission.hook, submission.caller);
            if (unwind)
                throw std::runtime_error("fixture unwind");
        }
        catch (const std::runtime_error&)
        {
        }
        return NativeDrawSplitSnapshot().posted == posted + 1;
    };

    // The worker settles each draw of the run by its own handle, and only then does the run let go of its span.
    {
        Rig        rig;
        const auto hold       = std::make_shared<Hold>();
        const auto dispatcher = start(rig, 4096, hold);
        install(*dispatcher);
        for (int i = 0; i < 5; ++i)
            REQUIRE(laneRoot(rig, false));
        hold->entered.wait();
        rig.ledger->Kick(0x10);
        UNSCOPED_INFO("five hits are in flight and the run owes all five verdicts");
        REQUIRE(rig.ledger->Snapshot().oldestRecord.find("awaiting 5 of 5 run draw verdicts") != std::string::npos);
        hold->release.release();
        DrainNativeDraws();
        remove();
        UNSCOPED_INFO("every hit was recorded once, on the worker, and the run owes nothing");
        REQUIRE((rig.recordedOnWorker == 5 && rig.recordedInline == 0 && rig.abandoned == 0));
        REQUIRE(!rig.OwesRunVerdicts());
        REQUIRE(rig.Failures().empty());
    }

    // An unwound root's hit is let go while the hits before it are still in flight: it fails the session
    // alone, and the hits that settle after the failure do not hold the run.
    {
        Rig        rig;
        const auto hold       = std::make_shared<Hold>();
        const auto dispatcher = start(rig, 4096, hold);
        install(*dispatcher);
        for (int i = 0; i < 4; ++i)
            REQUIRE(laneRoot(rig, false));
        hold->entered.wait();
        REQUIRE(!laneRoot(rig, true));
        hold->release.release();
        DrainNativeDraws();
        remove();
        UNSCOPED_INFO("the unwound draw was let go once and the rest recorded");
        REQUIRE((rig.abandoned == 1 && rig.recordedOnWorker == 4));
        REQUIRE(rig.Failures() == std::vector<std::string>{ "draw_abandoned" });
    }

    // A hit the queue has no room for is finished on the guest thread, where the lane drew it.
    {
        Rig        rig;
        const auto hold       = std::make_shared<Hold>();
        const auto dispatcher = start(rig, 1, hold);
        install(*dispatcher);
        REQUIRE(laneRoot(rig, false));
        hold->entered.wait();
        REQUIRE(laneRoot(rig, false));
        // The third root counts its inline finish before it waits for the worker: release the worker then.
        const auto  full    = static_cast<std::size_t>(NativeDrawSplitDecline::QueueFull);
        const auto  inline0 = NativeDrawSplitSnapshot().inlined[full];
        std::thread opener([&]
                           {
                               const auto deadline = std::chrono::steady_clock::now() + 10s;
                               while (NativeDrawSplitSnapshot().inlined[full] == inline0 && std::chrono::steady_clock::now() < deadline)
                                   std::this_thread::yield();
                               hold->release.release();
                           });
        const bool  third = laneRoot(rig, false);
        opener.join();
        UNSCOPED_INFO("the third hit found no room");
        REQUIRE(!third);
        DrainNativeDraws();
        remove();
        rig.ledger->Kick(0x10);
        UNSCOPED_INFO("two hits were recorded on the worker, one inline, and the run owes nothing");
        REQUIRE((rig.recordedOnWorker == 2 && rig.recordedInline == 1));
        REQUIRE(!rig.OwesRunVerdicts());
        REQUIRE(rig.Failures().empty());
    }

    // A ledger reset with hits in flight: they are recorded afterwards against nothing, and the new epoch's
    // first run settles as any other.
    {
        Rig        rig;
        const auto hold       = std::make_shared<Hold>();
        const auto dispatcher = start(rig, 4096, hold);
        install(*dispatcher);
        for (int i = 0; i < 3; ++i)
            REQUIRE(laneRoot(rig, false));
        hold->entered.wait();
        rig.ledger->BeginRingEpoch();
        rig.ledger->RegisterWriteback(0x1FC9C000 + rerevved::gpu::completion::kReadPointerOffset);
        hold->release.release();
        DrainNativeDraws();
        // A hit of a dropped run is recorded as an individual draw's is, so the frames' recorded count still matches
        // what the dispatcher numbered; only its ledger settle is a no-op.
        UNSCOPED_INFO("the dropped run's hits were all recorded, and their ledger settles touched nothing");
        REQUIRE((rig.recordedOnWorker == 3 && rig.Failures().empty() && dispatcher->NumberedThrough() == rig.recordedOnWorker));
        for (int i = 0; i < 2; ++i)
            REQUIRE(laneRoot(rig, false));
        DrainNativeDraws();
        remove();
        rig.ledger->Kick(0x10);
        REQUIRE((rig.recordedOnWorker == 5 && dispatcher->NumberedThrough() == rig.recordedOnWorker && !rig.OwesRunVerdicts() && rig.Failures().empty()));
    }
}

// native_draw_drain_help offline gate. Scene hits go through a real dispatcher and split worker, each with a real
// plan (64 in rotation, the scene hit shape: four bound frame textures with samplers, 7,680 bytes of constants, a
// clip plane, literal registers, shared payloads) and real delta constants on one chain. The worker's job joins and
// admits the hit as the assembler does, then runs a finish calibrated to the live job's finish-to-admission ratio.
// Each cycle posts hits, drains them untimed, posts a burst back to back and times the resolve drain on the posting
// thread. Option off and on alternate by block, ABBA; every block starts from the same seed and must record the same
// sequence (identity, verdict, number, admitted recipe digest).
namespace
{

#if REREVVED_DEVELOPER
std::string drainBenchEnvironment(const char* name)
{
#ifdef _MSC_VER
    char*       value = nullptr;
    std::size_t size  = 0;
    if (_dupenv_s(&value, &size, name) || !value)
        return {};
    std::string text(value);
    std::free(value);
    return text;
#else
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
#endif
}

std::size_t drainBenchCount(const char* name, std::size_t fallback, std::size_t low, std::size_t high)
{
    const auto text = drainBenchEnvironment(name);
    return text.empty() ? fallback : std::clamp<std::size_t>(std::stoul(text), low, high);
}

struct DrainBenchRig
{
    std::shared_ptr<HitPlan>                             plan;
    std::array<std::optional<NativeResolvedTexture>, 32> answers;
};

DrainBenchRig drainBenchRig(std::uint32_t variant)
{
    using rerevved::gpu::NativeDrawReplayIndices;
    using rerevved::gpu::NativeDrawReplayRecipe;
    DrainBenchRig rig;
    auto          native         = std::make_shared<NativeDrawReplayRecipe>();
    native->schemaVersion        = 2;
    native->width                = 1280;
    native->height               = 720;
    native->sampleCount          = 4;
    native->sampleMask           = 9;
    native->vertexShaderHash     = 1 + variant;
    native->pixelShaderHash      = 2 + variant * 3;
    native->vertexAttributeCount = 2;
    native->vertexStrideBytes    = 32;
    native->viewport             = { 0, 0, 1280, 720, 0, 1 };
    native->scissor              = { 0, 0, 1280, 720 };
    native->rasterizer.cull      = static_cast<decltype(native->rasterizer.cull)>(variant % 3);
    native->textureMask          = 15;
    for (std::size_t slot = 0; slot < 4; ++slot)
        native->textures[slot].width = native->textures[slot].height = 64;
    native->samplers.resize(4);
    native->samplers[1].minLinear  = true;
    native->samplers[2].anisotropy = 4;
    native->userClipPlane          = true;
    native->sharedConstants.assign(rerevved::gpu::kNativeGameplayUserClipPlaneOffset + 64, 0xAB);
    native->sharedVertexData = std::make_shared<const std::vector<std::uint8_t>>(64 * 32, std::uint8_t(variant));
    std::vector<std::uint32_t> indices(192);
    for (std::size_t i = 0; i < indices.size(); ++i)
        indices[i] = std::uint32_t((i * 7) % 64);
    native->sharedIndices                    = std::make_shared<const NativeDrawReplayIndices>(std::move(indices));
    native->indexCount                       = 192;
    native->sharedVertexShaderDxil           = std::make_shared<const std::vector<std::uint8_t>>(2048, std::uint8_t(1));
    native->sharedPixelShaderDxil            = std::make_shared<const std::vector<std::uint8_t>>(2048, std::uint8_t(2));
    rig.plan                                 = std::make_shared<HitPlan>();
    rig.plan->native                         = native;
    rig.plan->resolved                       = { { 4, 1 }, { 9, 0 }, { 11, 2 }, { 13, 3 } };
    rig.plan->detail                         = "synthetic scene hit with a detail text longer than the small string";
    rig.plan->vertexRegisters                = { { 0x4000, 0x11223344 }, { 0x4010, 0x01020304 }, { 0x43FF, 0x55667788 } };
    rig.plan->pixelRegisters                 = { { 0x4400, 0x99AABBCC }, { 0x4405, 1 }, { 0x4410, 5 }, { 0x47FF, 7 } };
    rig.answers[4].emplace().frameTextureId  = 100 + variant;
    rig.answers[9].emplace().frameTextureId  = 200 + variant;
    rig.answers[11].emplace().frameTextureId = 300 + variant;
    rig.answers[13].emplace().frameTextureId = 400 + variant;
    return rig;
}

// The recorded digest of an admitted recipe: its constants and frame texture ids. Taken after the timed drain.
std::uint64_t drainBenchDigest(const rerevved::gpu::NativeDrawReplayRecipe& recipe)
{
    std::array<std::uint64_t, 4> lanes{ 0x9E3779B97F4A7C15ULL, 0xC2B2AE3D27D4EB4FULL, 0x165667B19E3779F9ULL, 0x27D4EB2F165667C5ULL };
    const auto                   feed = [&](const auto& bytes)
    {
        for (std::size_t i = 0; i < bytes.size() / 8; ++i)
        {
            std::uint64_t word;
            std::memcpy(&word, bytes.data() + i * 8, 8);
            lanes[i % 4] = (lanes[i % 4] ^ word) * 0x100000001B3ULL;
        }
    };
    feed(recipe.vertexConstants);
    feed(recipe.pixelConstants);
    for (std::size_t slot = 0; slot < recipe.textures.size(); ++slot)
        lanes[slot % 4] = (lanes[slot % 4] ^ recipe.textures[slot].frameTextureId) * 0x100000001B3ULL;
    return lanes[0] ^ (lanes[1] << 1) ^ (lanes[2] << 2) ^ (lanes[3] << 3);
}

// What a record carries beyond its recipe: the admission's pipeline state, forecast, texture bindings and shared-payload
// extents, the refused recipe, the admission's detail text, the hit's end, calls, submission identity and ledger entry.
// What a hit's record keeps of the hit itself, taken when it is recorded because the hit is pooled after.
struct DrainBenchHitFacts
{
    int                                             end = 0;
    std::array<std::uint32_t, kNativeDrawHookCount> calls{};
    std::uint32_t                                   hook = 0, caller = 0;
    NativeDrawHitLedger                             ledger;
};
#endif

// The order in which a record meets its texture version objects: a version's identity is its place here, which is
// the same in every run, so two bindings or a binding and a recipe slot sharing one version differ from two versions.
struct DrainBenchVersions
{
    std::vector<const void*> seen;

    std::uint64_t indexOf(const void* version)
    {
        if (!version)
            return ~0ULL;
        const auto found = std::ranges::find(seen, version);
        if (found != seen.end())
            return std::uint64_t(found - seen.begin());
        seen.push_back(version);
        return seen.size() - 1;
    }
};

// One texture binding: its source, layouts, frame identity, swizzle and sampler, which version object it holds (by
// `versions`) and what that version holds (layout, subresources and payload bytes).
std::uint64_t drainBenchBindingDigest(const rerevved::gpu::NativeDrawReplayTextureBinding& binding, DrainBenchVersions& versions)
{
    std::uint64_t hash = 0xCBF29CE484222325ULL;
    const auto    feed = [&](const void* data, std::size_t size)
    {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 0x100000001B3ULL;
    };
    const auto scalar = [&](const auto& value)
    {
        feed(&value, sizeof(value));
    };
    scalar(std::uint32_t(binding.source));
    for (const auto* layout : { &binding.layout, &binding.ResourceLayout() })
        for (const auto value : { layout->width, layout->height, std::uint32_t(layout->format), layout->mipLevels, std::uint32_t(layout->dimension) })
            scalar(value);
    scalar(binding.frameTextureId);
    scalar(binding.swizzle);
    scalar(versions.indexOf(binding.textureVersion.get()));
    if (binding.textureVersion)
    {
        for (const auto& subresource : binding.textureVersion->Subresources())
            for (const auto value : { std::uint64_t(subresource.arraySlice), std::uint64_t(subresource.mipLevel), std::uint64_t(subresource.sourceOffset), std::uint64_t(subresource.rowBytes), std::uint64_t(subresource.rowCount) })
                scalar(value);
        if (const auto& payload = binding.textureVersion->Payload())
        {
            scalar(std::uint64_t(payload->size()));
            feed(payload->data(), payload->size());
        }
    }
    const auto& sampler = binding.sampler;
    for (const auto value : { sampler.minLinear, sampler.magLinear, sampler.mipLinear })
        scalar(value);
    scalar(sampler.anisotropy);
    scalar(sampler.address);
    scalar(sampler.border);
    scalar(sampler.minLod);
    scalar(sampler.maxLod);
    scalar(sampler.mipBias);
    return hash;
}

#if REREVVED_DEVELOPER
std::uint64_t drainBenchMetadataDigest(const rerevved::gpu::NativeDrawReplayAdmission* admission, const std::shared_ptr<const rerevved::gpu::NativeDrawReplayRecipe>& refused, const std::string& detail, const DrainBenchHitFacts& hit)
{
    std::uint64_t hash = 0xCBF29CE484222325ULL;
    const auto    feed = [&](const void* data, std::size_t size)
    {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 0x100000001B3ULL;
    };
    const auto scalar = [&](const auto& value)
    {
        feed(&value, sizeof(value));
    };
    DrainBenchVersions versions;
    scalar(std::uint8_t(admission != nullptr));
    if (admission)
    {
        const auto& key = admission->PipelineStateKey();
        feed(key.scalars.data(), key.scalars.size() * sizeof(key.scalars[0]));
        feed(key.flags.data(), key.flags.size());
        feed(key.extraTargets.data(), key.extraTargets.size());
        const auto& forecast = admission->Forecast();
        for (const auto value : { forecast.occurrences, forecast.owners, forecast.cpuKeys, forecast.subresources, forecast.textures, std::uint64_t(forecast.legacyKeyCapacity) })
            scalar(value);
        scalar(admission->ChargesEachOccurrence());
        scalar(std::uint64_t(admission->TextureBindings().size()));
        for (const auto& binding : admission->TextureBindings())
            scalar(drainBenchBindingDigest(binding, versions));
        for (const auto& texture : admission->Recipe().textures)
            scalar(versions.indexOf(texture.textureVersion.get()));
        std::string error;
        scalar(admission->ValidateSharedPayloads(error));
    }
    scalar(std::uint8_t(refused != nullptr));
    if (refused)
        scalar(rerevved::gpu::guest_d3d::NativeRecipeDigest(*refused));
    scalar(std::uint64_t(detail.size()));
    feed(detail.data(), detail.size());
    scalar(hit.end);
    feed(hit.calls.data(), hit.calls.size() * sizeof(hit.calls[0]));
    scalar(hit.hook);
    scalar(hit.caller);
    scalar(hit.ledger.span);
    scalar(hit.ledger.index);
    scalar(hit.ledger.open);
    return hash;
}

// The finish stand-in: `units` dependent rounds over the admitted recipe's first 64 bytes of constants, which the
// worker reads as Recorded reads an admission made on another thread.
void drainBenchFinish(const rerevved::gpu::NativeDrawReplayRecipe& recipe, unsigned units, std::uint64_t& mixed)
{
    std::uint64_t spent = mixed;
    for (unsigned unit = 0; unit < units; ++unit)
        for (std::size_t i = 0; i < 8 && i * 8 + 8 <= recipe.vertexConstants.size(); ++i)
        {
            std::uint64_t word;
            std::memcpy(&word, recipe.vertexConstants.data() + i * 8, 8);
            spent = (spent ^ word ^ unit) * 0x100000001B3ULL;
        }
    mixed = spent;
}

struct DrainBenchScene
{
    std::vector<DrainBenchRig> rigs;
    unsigned                   finishUnits = 0;
};

enum class DrainBenchMode
{
    Off,
    Help,
    Worker,
    Both,
};

const char* drainBenchModeName(DrainBenchMode mode)
{
    constexpr std::array<const char*, 4> names{ "off", "help", "worker", "both" };
    return names[std::size_t(mode)];
}

// One unit's run: `cycles` resolves, each after `run` hits.
struct DrainBenchPlan
{
    std::size_t cycles = 0, run = 0;
    // Nanoseconds between posts; 0 posts the run back to back and times it with its drain.
    double      intervalNs = 0;
    std::size_t evictKib   = 0;
};

struct DrainBenchUnit
{
    // The resolve drain of each cycle (paced runs) and the nanoseconds per hit from the first post to the drain's return (back to back).
    std::vector<double> drainNs, serviceNs;
    // Mean nanoseconds per post on the posting thread, its pacing wait and eviction left out.
    double                   postNs = 0;
    std::vector<std::string> recorded;
    NativeDrawSequencerStats stats;
    std::uint64_t            sink = 0;
};

constexpr std::uint32_t kDrainBenchHit      = 0x8250C768;
constexpr std::uint32_t kDrainBenchGraphics = 0x1000;

// One unit: a fresh dispatcher and chain from the same seed.
DrainBenchUnit drainBenchUnit(DrainBenchMode mode, const DrainBenchScene& scene, const DrainBenchPlan& plan)
{
    DrainBenchUnit out;
    HitDeltaState  chain;
    chain.producer.Enable(0);
    std::vector<std::uint8_t> shadow(0x3500);
    std::uint32_t             seed = 0x5EEDD8A1;
    const auto                next = [&]
    {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return seed;
    };
    for (auto& value : shadow)
        value = static_cast<std::uint8_t>(next());
    std::fill_n(shadow.begin(), 16, std::uint8_t{ 0 });
    std::size_t staged = 0;
    // Worker-only between the hit's begin and its record.
    std::uint64_t sink = 0;

    // The worker's records of the cycle, kept until the drain has been timed: what a frame would hold.
    struct Record
    {
        std::uint32_t                                                   id       = 0;
        int                                                             verdict  = -1;
        std::uint64_t                                                   sequence = 0;
        std::shared_ptr<const rerevved::gpu::NativeDrawReplayAdmission> admission;
        // The rest of what the record carries; digested after the timed drain.
        std::shared_ptr<const rerevved::gpu::NativeDrawReplayRecipe> refused;
        std::string                                                  detail;
        DrainBenchHitFacts                                           facts;
    };

    std::vector<Record> cycleRecords;
    cycleRecords.reserve(plan.run + 8);
    std::shared_ptr<const rerevved::gpu::NativeDrawReplayAdmission> finishing;
    std::shared_ptr<const rerevved::gpu::NativeDrawReplayRecipe>    finishingRefused;
    std::string                                                     finishingDetail;
    std::string                                                     failure;

    auto config                      = skipConfig();
    config.splitWorker               = true;
    config.sequencerCapacity         = 4096;
    config.sequencerSpinMicroseconds = 50;
    config.drainHelp                 = mode == DrainBenchMode::Help || mode == DrainBenchMode::Both;
    config.prepareWorker             = mode == DrainBenchMode::Worker || mode == DrainBenchMode::Both;
    config.began                     = [&](const NativeDrawSubmission& submission)
    {
        if (submission.caller != kDrainBenchHit)
            return;
        // Two or three changed groups per hit, as a scene draw's delta; the chain's thread and device never change.
        HitDeltaMasks masks;
        for (unsigned i = 0, n = 2 + next() % 2; i < n; ++i)
        {
            const bool        vertex = next() % 2 == 0;
            const std::size_t group  = next() % (vertex ? kHitDeltaVertexGroups : kHitDeltaPixelGroups);
            const std::size_t at     = kSceneFloatConstantWords.begin + (vertex ? 0 : kHitDeltaVertexGroups * 64) + group * 64;
            for (std::size_t b = 0; b < 64; ++b)
                shadow[at + b] = static_cast<std::uint8_t>(next());
            (vertex ? masks.vertex : masks.pixel) |= std::uint64_t{ 1 } << (63 - group);
        }
        const auto& rig = scene.rigs[staged % scene.rigs.size()];
        auto&       hit = StageNativeDrawHit();
        chain.producer.NoteRoot(std::this_thread::get_id(), kDrainBenchGraphics, &masks);
        CaptureHit(rig.plan, shadow, rig.answers, hit.block, &chain.producer, kDrainBenchGraphics);
        hit.delta              = &chain;
        hit.begin.depthSurface = std::uint32_t(++staged);
        PublishNativeDrawHit();
    };
    // As NativeFrameAssembler::JoinHit and PrepareHit with lean admission.
    config.hitJoin = [](NativeDrawHit& hit, NativeDrawHitPrepared& prepared)
    {
        prepared.joined = true;
        try
        {
            prepared.imaged = JoinHit(hit.block, hit.delta, prepared.image, prepared.sequenceError);
        }
        catch (...)
        {
            prepared.joinFailure = std::current_exception();
        }
    };
    config.hitPrepare = [](const NativeDrawHit& hit, const NativeDrawHitPrepared& prepared, NativeDrawHitResult& out)
    {
        try
        {
            if (prepared.joinFailure)
                std::rethrow_exception(prepared.joinFailure);
            std::string error;
            out.admitted = AdmitJoinedHitLean(hit.block, prepared.imaged ? prepared.image.data() : nullptr, out.detail, out.admission, out.refused, error, out.leaned);
        }
        catch (...)
        {
            out.failure = std::current_exception();
        }
        out.done = true;
    };
    config.hitBegan = [&](const NativeDrawSubmission&, NativeDrawHit& hit)
    {
        std::shared_ptr<const rerevved::gpu::NativeDrawReplayAdmission> admission;
        std::shared_ptr<const rerevved::gpu::NativeDrawReplayRecipe>    refused;
        std::string                                                     detail, error;
        bool                                                            admitted = false;
        try
        {
            if (auto* const block = CurrentNativeDrawHitPrepared(); block && block->Answer().done)
            {
                auto& result = block->Answer();
                if (result.failure)
                    std::rethrow_exception(result.failure);
                admitted  = result.admitted;
                admission = std::move(result.admission);
                refused   = std::move(result.refused);
                detail    = std::move(result.detail);
            }
            else
            {
                bool leaned = false;
                admitted    = AdmitHitLean(hit.block, detail, hit.delta, admission, refused, error, leaned);
            }
        }
        catch (const std::exception& exception)
        {
            failure = exception.what();
        }
        if (admitted && admission)
            drainBenchFinish(admission->Recipe(), scene.finishUnits, sink);
        finishing        = admitted ? std::move(admission) : nullptr;
        finishingRefused = std::move(refused);
        finishingDetail  = std::move(detail);
    };
    config.hitRecorded = [&](const NativeDrawSubmission& submission, NativeDrawHit& hit, std::optional<NativeDrawReason> verdict)
    {
        Record record{ hit.begin.depthSurface, verdict ? int(*verdict) : -1, submission.sequence, std::move(finishing), std::move(finishingRefused), std::move(finishingDetail), {} };
        record.facts.end    = hit.end;
        record.facts.calls  = hit.calls;
        record.facts.hook   = static_cast<std::uint32_t>(hit.submission.hook);
        record.facts.caller = static_cast<std::uint32_t>(hit.submission.caller);
        record.facts.ledger = hit.ledger;
        cycleRecords.push_back(std::move(record));
    };
    std::vector<std::uint8_t> evict(plan.evictKib * 1024);
    const auto                now = []
    {
        return std::chrono::steady_clock::now();
    };
    const auto ns = [](std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to)
    {
        return double(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
    };
    auto memory = guestMemory();
    {
        ScopedDispatcher dispatcher(std::move(config));
        install(dispatcher);
        const auto root = [&]
        {
            auto ctx = entry(kDrainBenchHit);
            sub_826A39F8(ctx, memory.data());
        };
        out.drainNs.reserve(plan.cycles);
        double      postTotal = 0;
        std::size_t posts     = 0;
        for (std::size_t cycle = 0; cycle < plan.cycles; ++cycle)
        {
            dispatcher.Drain(NativeDrawDrainSite::Other);
            if (plan.intervalNs <= 0)
            {
                const auto began = now();
                for (std::size_t i = 0; i < plan.run; ++i)
                    root();
                dispatcher.Drain(NativeDrawDrainSite::Resolve);
                out.serviceNs.push_back(ns(began, now()) / double(plan.run));
            }
            else
            {
                auto target = now();
                for (std::size_t i = 0; i < plan.run; ++i)
                {
                    while (now() < target)
                    {
                    }
                    for (std::size_t at = 0; at < evict.size(); at += 64)
                        evict[at] = static_cast<std::uint8_t>(evict[at] + 1);
                    const auto before = now();
                    root();
                    postTotal += ns(before, now());
                    ++posts;
                    target += std::chrono::nanoseconds(static_cast<std::int64_t>(plan.intervalNs));
                }
                const auto began = now();
                dispatcher.Drain(NativeDrawDrainSite::Resolve);
                out.drainNs.push_back(ns(began, now()));
            }
            for (const auto& record : cycleRecords)
                out.recorded.push_back(std::format("{} {} {} {:016X} {:016X} {:016X}", record.id, record.verdict, record.sequence, record.admission ? drainBenchDigest(record.admission->Recipe()) : 0, record.admission ? rerevved::gpu::guest_d3d::NativeRecipeDigest(record.admission->Recipe()) : 0, drainBenchMetadataDigest(record.admission.get(), record.refused, record.detail, record.facts)));
            cycleRecords.clear();
        }
        out.postNs = posts ? postTotal / double(posts) : 0.0;
        DrainNativeDraws();
        remove();
        out.stats = dispatcher.Sequencer();
    }
    out.sink = sink;
    if (!failure.empty())
        out.recorded.push_back("failure " + failure);
    return out;
}

double drainBenchMedian(std::vector<double> values)
{
    std::ranges::sort(values);
    const auto n = values.size();
    return n ? (n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2) : 0.0;
}

double drainBenchQuantile(std::vector<double> values, double q)
{
    std::ranges::sort(values);
    return values.empty() ? 0.0 : values[std::min(values.size() - 1, std::size_t(q * double(values.size() - 1) + 0.5))];
}

// Nanoseconds per call of `body`, the median of `blocks` blocks of `calls`.
template <class Body>
double drainBenchTime(std::size_t blocks, std::size_t calls, Body&& body)
{
    std::vector<double> means;
    for (std::size_t block = 0; block < blocks; ++block)
    {
        const auto began = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < calls; ++i)
            body(i);
        means.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count()) / double(calls));
    }
    return drainBenchMedian(std::move(means));
}
#endif

} // namespace

#if REREVVED_DEVELOPER
TEST_CASE("native_draw_drain_help_bench", "[.][renderer-research][native-draw-dispatch][timeout-900]")
{
    DispatchFixtures fixtures;
    // REREVVED_DRAIN_BENCH_MODE lists the modes to compare with off (worker, help, both; all three by default).
    // REREVVED_DRAIN_BENCH_SERVICE hits are posted back to back to time the service per hit; runs of REREVVED_DRAIN_BENCH_RUN
    // hits are then posted every ISSUE x (the same block's off service time per hit) for the resolve drain and the post
    // time, at ISSUE 0.78 and 0.65 (REREVVED_DRAIN_BENCH_ISSUE replaces the first). REREVVED_DRAIN_BENCH_EVICT_KIB writes that
    // much other memory before each paced post.
    const auto blocks   = drainBenchCount("REREVVED_DRAIN_BENCH_BLOCKS", 24, 4, 400);
    const auto cycles   = drainBenchCount("REREVVED_DRAIN_BENCH_CYCLES", 60, 4, 10000);
    const auto run      = drainBenchCount("REREVVED_DRAIN_BENCH_RUN", 200, 1, 10000);
    const auto service  = drainBenchCount("REREVVED_DRAIN_BENCH_SERVICE", 500, 10, 10000);
    const auto evictKib = drainBenchCount("REREVVED_DRAIN_BENCH_EVICT_KIB", 0, 0, 1 << 20);

    DrainBenchScene scene;
    for (std::uint32_t i = 0; i < 64; ++i)
        scene.rigs.push_back(drainBenchRig(i));

    // Calibration on this thread, over a chain of the rigs' hits: the join, the admission from the joined image,
    // the chain's own join and admission (the option-off job), and one finish pass.
    std::vector<std::uint8_t> shadow(0x3500, 0x3C);
    std::fill_n(shadow.begin(), 16, std::uint8_t{ 0 });
    constexpr std::size_t kCalibrate = 4096;
    HitDeltaState         joinChain, plainChain;
    joinChain.producer.Enable(0);
    plainChain.producer.Enable(0);
    std::vector<HitBlock> joinBlocks(kCalibrate), plainBlocks(kCalibrate);
    for (std::size_t i = 0; i < kCalibrate; ++i)
    {
        HitDeltaMasks masks;
        masks.vertex = std::uint64_t{ 1 } << (63 - i % 64);
        masks.pixel  = std::uint64_t{ 1 } << (63 - (i * 7) % kHitDeltaPixelGroups);
        shadow[kSceneFloatConstantWords.begin + (i % 64) * 64] ^= 0x11;
        const auto& rig = scene.rigs[i % scene.rigs.size()];
        auto        m   = masks;
        joinChain.producer.NoteRoot(std::this_thread::get_id(), kDrainBenchGraphics, &m);
        CaptureHit(rig.plan, shadow, rig.answers, joinBlocks[i], &joinChain.producer, kDrainBenchGraphics);
        m = masks;
        plainChain.producer.NoteRoot(std::this_thread::get_id(), kDrainBenchGraphics, &m);
        CaptureHit(rig.plan, shadow, rig.answers, plainBlocks[i], &plainChain.producer, kDrainBenchGraphics);
    }
    // A small ring of images, warm as a pooled hit's are.
    std::vector<std::array<std::uint8_t, kHitDeltaImageBytes>>      images(64);
    std::shared_ptr<const rerevved::gpu::NativeDrawReplayAdmission> admission;
    std::shared_ptr<const rerevved::gpu::NativeDrawReplayRecipe>    refused;
    std::string                                                     detail, error;
    bool                                                            leaned = false;
    std::uint64_t                                                   sink   = 0;
    // Warm each plan's prepared parts, as the bench's blocks find them after their first cycle.
    for (const auto& rig : scene.rigs)
    {
        const auto block = CaptureHit(rig.plan, shadow, rig.answers);
        REQUIRE(AdmitHitLean(block, detail, nullptr, admission, refused, error, leaned));
    }
    const auto plainNs = drainBenchTime(1, kCalibrate, [&](std::size_t i)
                                        {
                                            AdmitHitLean(plainBlocks[i], detail, &plainChain, admission, refused, error, leaned);
                                        });
    const auto splitNs = drainBenchTime(1, kCalibrate, [&](std::size_t i)
                                        {
                                            auto& image         = images[i % images.size()];
                                            bool  sequenceError = false;
                                            JoinHit(joinBlocks[i], &joinChain, image, sequenceError);
                                            AdmitJoinedHitLean(joinBlocks[i], image.data(), detail, admission, refused, error, leaned);
                                        });
    REQUIRE(admission);
    const auto unitNs = drainBenchTime(5, 200, [&](std::size_t)
                                       {
                                           drainBenchFinish(admission->Recipe(), 100, sink);
                                       }) /
                        100.0;
    // The live job: join and copy 0.22, the rest of the admission 0.44, the finish 0.34 of its samples.
    const double finishNs = plainNs * 0.34 / 0.66;
    scene.finishUnits     = unsigned(finishNs / std::max(0.1, unitNs) + 0.5);

    std::ostringstream report;
    report << std::format("native_draw_drain_help bench: {} blocks per mode, ABBA by block\n", blocks);
    report << std::format("calibration (ns per hit, this thread): option-off admission (chain join + admission) {:.0f}, option-on join + image copy + admission from the image {:.0f}, finish target {:.0f} = {} units of {:.1f}\n", plainNs, splitNs, finishNs, scene.finishUnits, unitNs);

    // The modes to compare with off: all three, or the comma-separated list of REREVVED_DRAIN_BENCH_MODE.
    std::vector<DrainBenchMode> modes;
    const auto                  modeText = drainBenchEnvironment("REREVVED_DRAIN_BENCH_MODE");
    // Off is a mode of its own: the option-off path measured against itself, for the run-to-run floor of every figure.
    // A name that is none of the modes fails the run instead of measuring nothing.
    {
        std::istringstream names(modeText);
        for (std::string name; std::getline(names, name, ',');)
        {
            bool known = false;
            for (const auto mode : { DrainBenchMode::Off, DrainBenchMode::Worker, DrainBenchMode::Help, DrainBenchMode::Both })
                known = known || name == drainBenchModeName(mode);
            UNSCOPED_INFO("REREVVED_DRAIN_BENCH_MODE names a mode that is not off, worker, help or both: " + name);
            REQUIRE(known);
        }
    }
    for (const auto mode : { DrainBenchMode::Off, DrainBenchMode::Worker, DrainBenchMode::Help, DrainBenchMode::Both })
        if (modeText.empty() ? mode != DrainBenchMode::Off : (',' + modeText + ',').find(std::string(",") + drainBenchModeName(mode) + ",") != std::string::npos)
            modes.push_back(mode);
    REQUIRE(!modes.empty());
    constexpr std::array<double, 2> kRatios{ 0.78, 0.65 };
    const auto                      issueOverride  = drainBenchEnvironment("REREVVED_DRAIN_BENCH_ISSUE");
    const std::array<double, 2>     ratios         = issueOverride.empty() ? kRatios : std::array<double, 2>{ std::stod(issueOverride), kRatios[1] };
    constexpr std::size_t           kServiceCycles = 6;

    // The first record stream seen for each kind of unit; every other unit of that kind must equal it.
    std::map<std::string, std::vector<std::string>> reference;
    std::string                                     firstDifference;
    const auto                                      same = [&](const std::string& kind, const DrainBenchUnit& unit, const char* who, std::size_t block)
    {
        auto [found, inserted] = reference.try_emplace(kind, unit.recorded);
        if (inserted || found->second == unit.recorded)
            return true;
        if (firstDifference.empty())
        {
            const auto& want = found->second;
            std::size_t at   = 0;
            while (at < want.size() && at < unit.recorded.size() && want[at] == unit.recorded[at])
                ++at;
            firstDifference = std::format("{} unit of block {} ({}): record {} is '{}', the reference has '{}' ({} against {} records)", who, block, kind, at, at < unit.recorded.size() ? unit.recorded[at] : "none", at < want.size() ? want[at] : "none", unit.recorded.size(), want.size());
        }
        return false;
    };

    bool        allIdentical = true;
    std::string gateMisses;
    for (const auto mode : modes)
    {
        std::vector<double>                serviceOff, serviceOn, serviceRatio;
        std::array<std::vector<double>, 2> drainOff, drainOn, postOff, postOn, drainDrop;
        NativeDrawSequencerStats           onStats;
        std::size_t                        onResolves = 0, onHits = 0;
        bool                               identical = true;
        const auto                         started   = std::chrono::steady_clock::now();
        for (std::size_t block = 0; block < blocks; ++block)
        {
            // ABBA: block 0 runs off first, block 1 the mode first, and so on, in each phase.
            const auto both = [&](std::size_t phase, const DrainBenchPlan& plan)
            {
                const bool     onFirst = (block + phase) % 2 == 1;
                DrainBenchUnit off, on;
                if (onFirst)
                {
                    on  = drainBenchUnit(mode, scene, plan);
                    off = drainBenchUnit(DrainBenchMode::Off, scene, plan);
                }
                else
                {
                    off = drainBenchUnit(DrainBenchMode::Off, scene, plan);
                    on  = drainBenchUnit(mode, scene, plan);
                }
                sink ^= off.sink ^ on.sink;
                return std::pair{ std::move(off), std::move(on) };
            };
            const auto kind = [&](std::size_t phase)
            {
                return phase == 0 ? std::string("service") : std::format("paced {:.2f}", ratios[phase - 1]);
            };
            auto [serviceOffUnit, serviceOnUnit] = both(0, { kServiceCycles, service, 0.0, evictKib });
            identical                            = same(kind(0), serviceOffUnit, "off", block) && identical;
            identical                            = same(kind(0), serviceOnUnit, drainBenchModeName(mode), block) && identical;
            const auto jb = drainBenchMedian(serviceOffUnit.serviceNs), sb = drainBenchMedian(serviceOnUnit.serviceNs);
            serviceOff.push_back(jb);
            serviceOn.push_back(sb);
            serviceRatio.push_back(jb > 0 ? sb / jb : 0.0);
            for (std::size_t r = 0; r < 2; ++r)
            {
                auto [offUnit, onUnit] = both(r + 1, { cycles, run, ratios[r] * jb, evictKib });
                identical              = same(kind(r + 1), offUnit, "off", block) && identical;
                identical              = same(kind(r + 1), onUnit, drainBenchModeName(mode), block) && identical;
                const auto off = drainBenchMedian(offUnit.drainNs), on = drainBenchMedian(onUnit.drainNs);
                drainOff[r].push_back(off);
                drainOn[r].push_back(on);
                drainDrop[r].push_back(off > 0 ? 100.0 * (off - on) / off : 0.0);
                postOff[r].push_back(offUnit.postNs);
                postOn[r].push_back(onUnit.postNs);
                if (r == 0)
                {
                    onStats.helpDrains += onUnit.stats.helpDrains;
                    onStats.helpJobs += onUnit.stats.helpJobs;
                    onStats.helpWorkerAhead += onUnit.stats.helpWorkerAhead;
                    onStats.helpWorkerWaits += onUnit.stats.helpWorkerWaits;
                    onStats.prepareJobs += onUnit.stats.prepareJobs;
                    onStats.prepareSteals += onUnit.stats.prepareSteals;
                    onStats.prepareWakes += onUnit.stats.prepareWakes;
                    onStats.prepareSpinNanoseconds += onUnit.stats.prepareSpinNanoseconds;
                    onResolves += cycles;
                    onHits += cycles * run;
                }
            }
        }
        allIdentical        = allIdentical && identical;
        const auto seconds  = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        const auto resolves = double(std::max<std::size_t>(1, onResolves));
        report << std::format("\nmode {} against off ({} blocks, {:.1f} s)\n", drainBenchModeName(mode), blocks, seconds);
        report << std::format("  service, {} hits back to back: j_b (off) {:.0f} ns per hit, s_b ({}) {:.0f}; s_b / j_b: median of blocks {:.3f}, min {:.3f}, max {:.3f}\n", service, drainBenchMedian(serviceOff), drainBenchModeName(mode), drainBenchMedian(serviceOn), drainBenchMedian(serviceRatio), drainBenchQuantile(serviceRatio, 0.0), drainBenchQuantile(serviceRatio, 1.0));
        for (std::size_t r = 0; r < 2; ++r)
            report << std::format("  paced at {:.2f} x j_b, {} hits per resolve: drain per resolve, median of block medians: off {:.0f} ns, {} {:.0f} ns, drop {:.1f}% (blocks: min {:.1f}%, max {:.1f}%); post time per post: off {:.0f} ns, {} {:.0f} ns, difference {:.0f} ns\n",
                                  ratios[r],
                                  run,
                                  drainBenchMedian(drainOff[r]),
                                  drainBenchModeName(mode),
                                  drainBenchMedian(drainOn[r]),
                                  100.0 * (drainBenchMedian(drainOff[r]) - drainBenchMedian(drainOn[r])) / std::max(1.0, drainBenchMedian(drainOff[r])),
                                  drainBenchQuantile(drainDrop[r], 0.0),
                                  drainBenchQuantile(drainDrop[r], 1.0),
                                  drainBenchMedian(postOff[r]),
                                  drainBenchModeName(mode),
                                  drainBenchMedian(postOn[r]),
                                  drainBenchMedian(postOn[r]) - drainBenchMedian(postOff[r]));
        report << std::format("  {} at {:.2f}, per resolve: prepare worker published {:.1f} of {:.1f} hits, steals {:.2f}, wakes {:.2f}, polled {:.0f} ns; drains that helped {:.2f}, drain prepared {:.1f}, draw worker prepared ahead {:.1f}, draw worker waits {:.2f}\n",
                              drainBenchModeName(mode),
                              ratios[0],
                              double(onStats.prepareJobs) / resolves,
                              double(onHits) / resolves,
                              double(onStats.prepareSteals) / resolves,
                              double(onStats.prepareWakes) / resolves,
                              double(onStats.prepareSpinNanoseconds) / resolves,
                              double(onStats.helpDrains) / resolves,
                              double(onStats.helpJobs) / resolves,
                              double(onStats.helpWorkerAhead) / resolves,
                              double(onStats.helpWorkerWaits) / resolves);
        report << std::format("  records (identity, verdict, number, recipe digests, admission metadata and ledger digest, in order) identical across all units on and off: {}\n", identical ? "yes" : "no");
        if (mode == DrainBenchMode::Worker)
        {
            const auto drop0 = 100.0 * (drainBenchMedian(drainOff[0]) - drainBenchMedian(drainOn[0])) / std::max(1.0, drainBenchMedian(drainOff[0]));
            const auto drop1 = 100.0 * (drainBenchMedian(drainOff[1]) - drainBenchMedian(drainOn[1])) / std::max(1.0, drainBenchMedian(drainOff[1]));
            const auto post  = drainBenchMedian(postOn[0]) - drainBenchMedian(postOff[0]);
            const auto ratio = drainBenchMedian(serviceRatio);
            report << std::format("  gate: (1) s_b / j_b {:.3f} <= 0.70: {}; (2) drain drop {:.1f}% >= 75 at {:.2f} and {:.1f}% >= 50 at {:.2f}: {}; (3) post time difference {:.0f} ns <= 30: {}; (4) records identical: {}\n", ratio, ratio <= 0.70 ? "pass" : "FAIL", drop0, ratios[0], drop1, ratios[1], drop0 >= 75.0 && drop1 >= 50.0 ? "pass" : "FAIL", post, post <= 30.0 ? "pass" : "FAIL", identical ? "pass" : "FAIL");
            if (ratio > 0.70)
                gateMisses += std::format("(1) s_b / j_b {:.3f}; ", ratio);
            if (drop0 < 75.0 || drop1 < 50.0)
                gateMisses += std::format("(2) drain drop {:.1f}% / {:.1f}%; ", drop0, drop1);
            if (post > 30.0)
                gateMisses += std::format("(3) post difference {:.0f} ns; ", post);
            if (!identical)
                gateMisses += "(4) records differ; ";
        }
    }
    if (!firstDifference.empty())
        report << "\nfirst differing record: " << firstDifference << "\n";
    report << std::format("\nsink {:016X}\n", sink);
    UNSCOPED_INFO("every unit recorded the same sequence: " + firstDifference);
    CHECK(allIdentical);
    std::cout << report.str();
    if (!gateMisses.empty())
        std::cout << "gate missed: " << gateMisses << "\n";
    UNSCOPED_INFO("gate missed: " + gateMisses);
    CHECK(gateMisses.empty());
    if (const auto out = drainBenchEnvironment("REREVVED_BENCH_OUT"); !out.empty())
        std::ofstream(std::filesystem::path(out) / "drain-help-bench.txt", std::ios::binary) << report.str();
}
#endif

TEST_CASE("native_draw_drain_help", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testDrainHelp();
}

// The prepare worker reuses a constant file the draw worker retired, and a held supply lock delays neither side.
TEST_CASE("native_constant_file_supply", "[ctest][native-draw-dispatch][timeout-60]")
{
    using namespace rerevved::gpu;
    OpenNativeConstantFileSupply();
    const auto closed = [](auto*)
    {
        CloseNativeConstantFileSupply();
    };
    const std::unique_ptr<void, decltype(closed)> guard(reinterpret_cast<void*>(1), closed);
    const auto                                    onThread = [](NativeConstantFileRole role, auto&& body)
    {
        std::thread([&]
                    {
                        SetNativeConstantFileRole(role);
                        body();
                    })
            .join();
    };
    const void* retired = nullptr;
    onThread(NativeConstantFileRole::Shared, [&]
             {
                 auto file = TakeNativeConstantFile();
                 retired   = file.data();
                 ReturnNativeConstantFile(file);
             });
    UNSCOPED_INFO("a thread other than the prepare worker offered the retired file to the supply");
    REQUIRE(NativeConstantFileSupplySize() == 1);
    const void* reused = nullptr;
    onThread(NativeConstantFileRole::PrepareWorker, [&]
             {
                 reused = TakeNativeConstantFile().data();
             });
    UNSCOPED_INFO("the prepare worker took that file, not a fresh one");
    REQUIRE(reused == retired);

    // A held supply lock: the draw worker returns to the shared pool and the prepare worker allocates, both at once.
    std::atomic<bool> workerDone{ false }, helperDone{ false };
    std::latch        held(1), release(1);
    std::thread       holder([&]
                             {
                           std::lock_guard lock(NativeConstantFileSupplyMutexForTest());
                           held.count_down();
                           release.wait();
                             });
    held.wait();
    std::thread worker([&]
                       {
                           for (unsigned i = 0; i < 8; ++i)
                           {
                               auto file = TakeNativeConstantFile();
                               ReturnNativeConstantFile(file);
                           }
                           workerDone = true;
                       });
    std::thread helper([&]
                       {
                           SetNativeConstantFileRole(NativeConstantFileRole::PrepareWorker);
                           for (unsigned i = 0; i < 8; ++i)
                               (void)TakeNativeConstantFile();
                           helperDone = true;
                       });
    const auto  until = std::chrono::steady_clock::now() + 3s;
    while (!(workerDone && helperDone) && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(1ms);
    const bool bothDone = workerDone && helperDone;
    release.count_down();
    holder.join();
    worker.join();
    helper.join();
    UNSCOPED_INFO("neither side waited for the held supply lock");
    REQUIRE(bothDone);
}

TEST_CASE("native_draw_join_order", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testJoinOrder();
}

TEST_CASE("native_draw_prepare_worker", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testPrepareWorker();
}

// The bench's record digest tells two texture versions of one layout apart, and the same contents in two versions alike.
TEST_CASE("native_draw_bench_digest_texture_version", "[ctest][native-draw-dispatch][timeout-60]")
{
    using namespace rerevved::gpu;
    const NativeDrawReplayTextureLayout layout{ .width = 2, .height = 2 };
    const auto                          bind = [&](std::uint8_t fill)
    {
        std::vector<std::uint8_t>                          bytes(16, fill);
        const std::array<std::span<const std::uint8_t>, 1> sources{ std::span<const std::uint8_t>(bytes) };
        NativeDrawReplayTexture                            texture;
        std::string                                        error;
        REQUIRE(PackNativeDrawReplayTextureVersion(layout, sources, texture, error));
        NativeDrawReplayTextureBinding binding;
        binding.layout         = layout;
        binding.textureVersion = texture.textureVersion;
        return binding;
    };
    const auto first = bind(1), again = bind(1), other = bind(2);
    REQUIRE(first.textureVersion != again.textureVersion);
    UNSCOPED_INFO("the same contents in another version digest alike, other contents differently");
    const auto digest = [](const NativeDrawReplayTextureBinding& binding)
    {
        DrainBenchVersions versions;
        return drainBenchBindingDigest(binding, versions);
    };
    REQUIRE(digest(first) == digest(again));
    REQUIRE(digest(first) != digest(other));
    // Two bindings on one version object digest unlike two on equal versions.
    DrainBenchVersions shared, apart;
    const auto         sharedPair = drainBenchBindingDigest(first, shared) ^ (drainBenchBindingDigest(first, shared) * 31);
    const auto         apartPair  = drainBenchBindingDigest(first, apart) ^ (drainBenchBindingDigest(again, apart) * 31);
    UNSCOPED_INFO("a binding repeating a version differs from one meeting an equal version");
    REQUIRE(sharedPair != apartPair);
}

TEST_CASE("native_draw_run_hit_lifecycle", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testDrawRunHitLifecycle();
}

TEST_CASE("native_draw_dispatch", "[ctest][native-draw-dispatch][timeout-60]")
{
    runDispatch();
}

TEST_CASE("native_drain_census", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testDrainCensus();
    testDrainCensusClasses();
    testDrainCensusFixtures();
    testDrainCensusAuxOnly();
}

TEST_CASE("native_hit_constant_delta", "[ctest][native-draw-dispatch][timeout-60]")
{
    runHitConstantDelta();
}

TEST_CASE("native_scene_lane_consume", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testSceneLaneConsume();
}

TEST_CASE("native_scene_lane_root", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testSceneLaneRoot();
}

TEST_CASE("native_scene_lane_parts", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testSceneLaneParts();
}

TEST_CASE("native_scene_input_epoch_device", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testSceneInputEpochDevice();
}

TEST_CASE("native_draw_profile", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testDrawProfile();
}

TEST_CASE("native_scene_lane_masks", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testSceneLaneMasks();
}

TEST_CASE("native_scene_lane_nested", "[ctest][native-draw-dispatch][timeout-60]")
{
    DispatchFixtures fixtures;
    testSceneLaneNested();
}

TEST_CASE("native_shadow_record", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowRecord();
}

TEST_CASE("native_shadow_worker", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerTransport();
}

TEST_CASE("native_shadow_worker_mismatch", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerMismatch();
}

TEST_CASE("native_shadow_worker_refused_post", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerRefusedPost();
}

TEST_CASE("native_shadow_worker_threads", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerThreads();
}

TEST_CASE("native_shadow_worker_identify", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerIdentify();
}

TEST_CASE("native_shadow_worker_root_ends", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerRootEnds();
}

TEST_CASE("native_shadow_worker_off", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerOff();
}

TEST_CASE("native_shadow_worker_shutdown", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerShutdown();
}

TEST_CASE("native_shadow_worker_skips_mismatch", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerSkipsMismatch();
}

TEST_CASE("native_shadow_worker_thread_numbers", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerThreadNumbers();
}

TEST_CASE("native_shadow_worker_deferred", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerDeferred();
}

TEST_CASE("native_shadow_worker_auxiliary", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerAuxiliary();
}

TEST_CASE("native_shadow_worker_spin_drain", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerSpinDrain();
}

TEST_CASE("native_shadow_worker_sampling", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerSampling();
}

TEST_CASE("native_shadow_worker_unreadable", "[ctest][native-draw-dispatch][timeout-60]")
{
    runShadowWorkerUnreadable();
}

TEST_CASE("native_draw_page_proofs", "[ctest][native-draw-dispatch][timeout-60]")
{
    GuestPageProofs             proofs;
    std::vector<std::uint32_t>  asked;
    std::optional<std::uint8_t> answer = std::uint8_t{ 3 };
    const auto                  query  = [&](std::uint32_t low, std::uint32_t high)
    {
        CHECK(high == low + 0xFFF);
        asked.push_back(low);
        return answer;
    };
    CHECK(proofs.Access(0x82001000, 0x82001003, query) == std::uint8_t{ 3 });
    CHECK(proofs.Access(0x82001FFC, 0x82001FFF, query) == std::uint8_t{ 3 });
    CHECK(asked == std::vector<std::uint32_t>{ 0x82001000 });
    // A span over two pages is never answered from a proof, nor asked as one.
    CHECK(!proofs.Access(0x82001FFE, 0x82002001, query));
    CHECK(!proofs.Access(0x82001004, 0x82001000, query));
    CHECK(asked.size() == 1);
    // An answer is per page: the neighbor is asked and keeps its own access.
    answer = std::uint8_t{ 1 };
    CHECK(proofs.Access(0x82002000, 0x82002003, query) == std::uint8_t{ 1 });
    CHECK(proofs.Access(0x82001010, 0x82001013, query) == std::uint8_t{ 3 });
    answer = std::uint8_t{ 0 };
    CHECK(proofs.Access(0x82003000, 0x82003003, query) == std::uint8_t{ 0 });
    CHECK(proofs.Access(0x82003008, 0x8200300B, query) == std::uint8_t{ 0 });
    CHECK(asked == std::vector<std::uint32_t>{ 0x82001000, 0x82002000, 0x82003000 });
    // A declined query is not kept.
    answer.reset();
    CHECK(!proofs.Access(0x82004000, 0x82004003, query));
    CHECK(!proofs.Access(0x82004000, 0x82004003, query));
    CHECK(asked.size() == 5);
    // Clear forgets every page, so the next stretch asks again.
    answer = std::uint8_t{ 1 };
    proofs.Clear();
    CHECK(proofs.Access(0x82001000, 0x82001003, query) == std::uint8_t{ 1 });
    CHECK(asked.size() == 6);
    // More pages than slots: an evicted page is asked again, never answered stale.
    proofs.Clear();
    asked.clear();
    for (std::uint32_t page = 0; page < GuestPageProofs::kSlots + 3; ++page)
    {
        answer = static_cast<std::uint8_t>(page & 3);
        CHECK(proofs.Access(0x90000000 + (page << 12), 0x90000003 + (page << 12), query) == answer);
    }
    for (std::uint32_t page = 0; page < GuestPageProofs::kSlots + 3; ++page)
    {
        answer = static_cast<std::uint8_t>(page & 3);
        CHECK(proofs.Access(0x90000000 + (page << 12), 0x90000003 + (page << 12), query) == answer);
    }
    CHECK(proofs.hits + proofs.queries == 9 + 2 * (GuestPageProofs::kSlots + 3));
    // The scope and the counters are inert without an active dispatcher.
    {
        const NativeDrawPageScope outer;
        const NativeDrawPageScope inner;
    }
    const auto counts = TakeNativeDrawPageProofCounts();
    CHECK((counts.hits == 0 && counts.queries == 0 && counts.pinHits == 0 && counts.pinProofs == 0));
}

TEST_CASE("native_draw_page_proofs_recent", "[ctest][native-draw-dispatch][timeout-60]")
{
    std::map<std::uint32_t, std::uint8_t> table;
    std::vector<std::uint32_t>            asked;
    const auto                            query = [&](std::uint32_t low, std::uint32_t) -> std::optional<std::uint8_t>
    {
        asked.push_back(low >> 12);
        const auto found = table.find(low >> 12);
        if (found == table.end())
            return std::nullopt;
        return found->second;
    };
    // Over more pages than slots, with eviction, every answer equals a fresh query.
    for (std::uint32_t page = 0; page < 12; ++page)
        if (page != 5)
            table[0x90000 + page] = static_cast<std::uint8_t>(page & 3);
    GuestPageProofs proofs;
    std::uint32_t   seed = 12345;
    for (int i = 0; i < 400; ++i)
    {
        seed                       = seed * 1664525U + 1013904223U;
        const std::uint32_t page   = (seed >> 16) % 12;
        const std::uint32_t offset = (seed >> 4) & 0xFFC;
        const auto          first  = (0x90000 + page) << 12 | offset;
        const auto          got    = proofs.Access(first, first + 3, query);
        const auto          want   = table.find(0x90000 + page);
        CHECK((want == table.end() ? !got.has_value() : got == want->second));
    }
    // A run on one page is one query and the rest hits.
    proofs.Clear();
    proofs.hits = proofs.queries = 0;
    asked.clear();
    for (std::uint32_t i = 0; i < 5; ++i)
        CHECK(proofs.Access(0x90003000 + i * 4, 0x90003003 + i * 4, query) == std::uint8_t{ 3 });
    CHECK((asked.size() == 1 && proofs.queries == 1 && proofs.hits == 4));
}

TEST_CASE("native_draw_device_pin", "[ctest][native-draw-dispatch][timeout-60]")
{
    constexpr std::uint32_t                              kBase = 0x40001000, kSize = 0x3500;
    GuestDevicePin                                       pin;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> asked;
    std::optional<std::uint8_t>                          answer = std::uint8_t{ 3 };
    const auto                                           query  = [&](std::uint32_t low, std::uint32_t high)
    {
        asked.emplace_back(low, high);
        return answer;
    };
    // One query for the whole block, then no query for any word inside it.
    CHECK(pin.Prove(kBase, kSize, 1, query));
    CHECK((asked.size() == 1 && asked[0] == std::pair{ kBase, kBase + kSize - 1 }));
    CHECK(pin.Access(kBase, kBase + 3, 1) == std::uint8_t{ 3 });
    CHECK(pin.Access(kBase + kSize - 4, kBase + kSize - 1, 1) == std::uint8_t{ 3 });
    CHECK(pin.Access(kBase + 0x2ABC, kBase + 0x2ABF, 1) == std::uint8_t{ 3 });
    // A second root on the same device in the same frame proves nothing again.
    CHECK(pin.Prove(kBase, kSize, 1, query));
    CHECK(asked.size() == 1);
    // One byte past either end, or a range that starts inside and ends past, is not answered.
    CHECK(!pin.Access(kBase + kSize, kBase + kSize + 3, 1));
    CHECK(!pin.Access(kBase + kSize - 2, kBase + kSize + 1, 1));
    CHECK(!pin.Access(kBase - 1, kBase + 2, 1));
    CHECK(!pin.Access(kBase + 8, kBase + 4, 1));
    CHECK((pin.hits == 3 && pin.proofs == 1));
    // A new frame generation drops the pin on first use and proves again.
    CHECK(!pin.Access(kBase, kBase + 3, 2));
    CHECK(!pin.length);
    CHECK(pin.Prove(kBase, kSize, 2, query));
    CHECK(asked.size() == 2);
    // A pin of an older generation is not kept by Prove either.
    CHECK(pin.Prove(kBase, kSize, 3, query));
    CHECK(asked.size() == 3);
    // Another device proves again, and the old one is gone.
    CHECK(pin.Prove(kBase + 0x10000, kSize, 3, query));
    CHECK(asked.size() == 4);
    CHECK(!pin.Access(kBase, kBase + 3, 3));
    CHECK(pin.Access(kBase + 0x10000, kBase + 0x10003, 3) == std::uint8_t{ 3 });
    // The kept bits are the answer's: a block without write access stays read-only.
    answer = std::uint8_t{ 1 };
    CHECK(pin.Prove(kBase + 0x20000, kSize, 3, query));
    CHECK(pin.Access(kBase + 0x20000, kBase + 0x20003, 3) == std::uint8_t{ 1 });
    // A declined answer leaves no pin, drops the old one and is asked again.
    answer.reset();
    const auto declined = asked.size();
    CHECK(!pin.Prove(kBase + 0x30000, kSize, 3, query));
    CHECK(!pin.Prove(kBase + 0x30000, kSize, 3, query));
    CHECK(asked.size() == declined + 2);
    CHECK(!pin.Access(kBase + 0x20000, kBase + 0x20003, 3));
    CHECK(!pin.Access(kBase + 0x30000, kBase + 0x30003, 3));
    // A block that is null or runs past the address space is never asked.
    CHECK(!pin.Prove(0, kSize, 3, query));
    CHECK(!pin.Prove(0xFFFFFFFFU - kSize + 1, kSize, 3, query));
    CHECK(asked.size() == declined + 2);
    answer = std::uint8_t{ 3 };
    CHECK(pin.Prove(0xFFFFFFFFU - kSize, kSize, 3, query));
    CHECK(asked.back().second == 0xFFFFFFFFU - 1);
}

namespace
{

// A word reader over one block of guest bytes at kViewBlock, as the dispatcher's reader is over kernel memory.
constexpr std::uint32_t          kViewBlock = 0x40001000, kViewSize = 0x3500;
thread_local const std::uint8_t* viewBytes = nullptr;

bool readViewBlock(const std::uint8_t*, std::uint32_t address, std::uint32_t& value)
{
    if (!viewBytes || address < kViewBlock || address - kViewBlock > kViewSize - 4)
        return false;
    std::memcpy(&value, viewBytes + (address - kViewBlock), sizeof(value));
    value = std::byteswap(value);
    return true;
}

// Answers every address with a value of its own, and counts its calls.
thread_local std::uint64_t wideReads = 0;

bool readWide(const std::uint8_t*, std::uint32_t address, std::uint32_t& value)
{
    ++wideReads;
    value = address * 2654435761U + 1;
    return true;
}

} // namespace

TEST_CASE("native_draw_device_view", "[ctest][native-draw-dispatch][timeout-60]")
{
    std::vector<std::uint8_t> block(kViewSize);
    std::uint32_t             seed = 12345;
    for (auto& byte : block)
    {
        seed = seed * 1664525U + 1013904223U;
        byte = static_cast<std::uint8_t>(seed >> 24);
    }
    viewBytes                       = block.data();
    std::uint64_t              hits = 0;
    std::atomic<std::uint64_t> epoch{ 7 };
    NativeDrawDeviceView       view{ block.data(), kViewBlock, kViewSize, &hits, &epoch, 7 };

    // Every word the block holds, aligned or not, reads as the reader reads it, and counts one hit.
    std::uint64_t expectedHits = 0;
    for (std::uint32_t offset = 0; offset <= kViewSize - 4; offset += (offset % 64 == 0 ? 1 : 7))
    {
        std::uint32_t want = 0, got = 0;
        REQUIRE(readViewBlock(nullptr, kViewBlock + offset, want));
        REQUIRE(view.Word(kViewBlock + offset, got));
        CHECK(got == want);
        ++expectedHits;
    }
    CHECK(hits == expectedHits);

    // Outside the block, or straddling its ends, the view declines and counts nothing; so does an address past 2^32.
    hits               = 0;
    std::uint32_t word = 0xABCD;
    CHECK(!view.Word(kViewBlock - 1, word));
    CHECK(!view.Word(kViewBlock - 4, word));
    CHECK(!view.Word(kViewBlock + kViewSize - 3, word));
    CHECK(!view.Word(kViewBlock + kViewSize, word));
    CHECK(!view.Word(0, word));
    CHECK(!view.Word(0xFFFFFFFCU, word));
    CHECK((hits == 0 && word == 0xABCD));
    CHECK(view.Word(kViewBlock + kViewSize - 4, word));

    // The root's read: the view for words it covers, the reader for the rest, with the same values either way.
    NativeDrawRootView root;
    root.read   = readViewBlock;
    root.device = view;
    NativeDrawRootView viewless;
    viewless.read = readViewBlock;
    for (const std::uint32_t address : { kViewBlock, kViewBlock + 0x2ABC, kViewBlock + 0x3198, kViewBlock + kViewSize - 4, kViewBlock + kViewSize, kViewBlock - 4 })
    {
        std::uint32_t viewed = 1, plain = 2, direct = 3;
        const bool    okViewed = root.Read(address, viewed), okPlain = viewless.Read(address, plain), okDirect = readViewBlock(nullptr, address, direct);
        CHECK(okViewed == okDirect);
        CHECK(okPlain == okDirect);
        if (okDirect)
        {
            CHECK(viewed == direct);
            CHECK(plain == direct);
        }
    }

    // A populated view over a reader that answers everywhere: words outside the block and a word straddling its end
    // come from the reader with the reader's values, and no hit is counted.
    {
        hits      = 0;
        wideReads = 0;
        NativeDrawRootView wide;
        wide.read         = readWide;
        wide.device       = view;
        std::uint32_t got = 0;
        for (const std::uint32_t address : { kViewBlock - 4, kViewBlock - 1, kViewBlock + kViewSize - 3, kViewBlock + kViewSize - 1, kViewBlock + kViewSize, 0x1000U, 0xFFFFFFFCU })
        {
            std::uint32_t want = 0;
            REQUIRE(readWide(nullptr, address, want));
            got = 0;
            CHECK(wide.Read(address, got));
            CHECK(got == want);
        }
        CHECK(hits == 0);
        CHECK(wideReads == 14);
        // Inside the block the view answers and the reader is not called.
        wideReads           = 0;
        std::uint32_t plain = 0, viewed = 0;
        CHECK(readViewBlock(nullptr, kViewBlock + 0x2ABC, plain));
        CHECK(wide.Read(kViewBlock + 0x2ABC, viewed));
        CHECK((viewed == plain && wideReads == 0 && hits == 1));

        // A moved pin epoch declines the view for every word, in the block or not: the reader answers, no hit counts.
        hits      = 0;
        wideReads = 0;
        epoch.store(8);
        for (const std::uint32_t address : { kViewBlock, kViewBlock + 0x2ABC, kViewBlock + kViewSize - 4 })
        {
            std::uint32_t want = 0;
            REQUIRE(readWide(nullptr, address, want));
            got = 0;
            CHECK(!view.Word(address, got));
            CHECK(wide.Read(address, got));
            CHECK(got == want);
        }
        CHECK((hits == 0 && wideReads == 6));
        epoch.store(7);
        CHECK(view.Word(kViewBlock, got));
    }

    // A block the pin could not prove leaves no view and a reader that fails: every read refuses, as the old reader did.
    NativeDrawRootView unreadable;
    unreadable.read = [](const std::uint8_t*, std::uint32_t, std::uint32_t&)
    {
        return false;
    };
    CHECK(!unreadable.Read(kViewBlock, word));
    CHECK(!NativeDrawRootView{}.Read(kViewBlock, word));
    CHECK(!NativeDrawDeviceView{}.Word(kViewBlock, word));

    // The gate over a word already read agrees with the gate over a reader of that word.
    for (const std::uint32_t top : { 0x00U, 0x01U, 0x20U, 0x21U, 0x40U, 0x61U, 0xFFU })
    {
        std::vector<std::uint8_t> shadow(kViewSize);
        const std::uint32_t       tilingWord = top << 24 | 0x00123456U;
        const std::uint32_t       raw        = std::byteswap(tilingWord);
        std::memcpy(shadow.data() + 0x2ABC, &raw, sizeof(raw));
        viewBytes          = shadow.data();
        std::uint8_t byteA = 0, byteB = 0;
        CHECK(IndexedBufferConsumeGate(readViewBlock, nullptr, kViewBlock, &byteA) == IndexedBufferGateFromWord(tilingWord, &byteB));
        CHECK(byteA == byteB);
    }
    viewBytes = nullptr;
}

TEST_CASE("native_draw_dirty_clear_block", "[ctest][native-draw-dispatch][timeout-60]")
{
    constexpr unsigned                                   kNeeded = 3;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> asked;
    std::map<std::uint32_t, std::uint8_t>                pages; // 4 KiB page number to access; a missing page declines
    const auto                                           access = [&](std::uint32_t low, std::uint32_t high) -> std::optional<std::uint8_t>
    {
        asked.emplace_back(low, high);
        CHECK((low >> 12) == (high >> 12));
        const auto found = pages.find(low >> 12);
        if (found == pages.end())
            return std::nullopt;
        return found->second;
    };
    const auto fits = [&](std::uint32_t first, std::uint32_t size)
    {
        asked.clear();
        return BlockHasAccess(first, size, kNeeded, access);
    };

    // A block inside one page asks that page's part once.
    pages[0x82001] = 3;
    CHECK(fits(0x82001010, 0x28));
    CHECK((asked == std::vector<std::pair<std::uint32_t, std::uint32_t>>{ { 0x82001010, 0x82001037 } }));
    // Unreadable, read-only and write-only pages refuse; extra bits are fine.
    pages[0x82001] = 0;
    CHECK(!fits(0x82001010, 0x28));
    pages[0x82001] = 1;
    CHECK(!fits(0x82001010, 0x28));
    pages[0x82001] = 2;
    CHECK(!fits(0x82001010, 0x28));
    pages[0x82001] = 7;
    CHECK(fits(0x82001010, 0x28));
    // A declined page refuses.
    pages.erase(0x82001);
    CHECK(!fits(0x82001010, 0x28));
    // A block over a page boundary is refused without a query, whatever both pages answer.
    pages[0x82001] = 3;
    pages[0x82002] = 3;
    CHECK(!fits(0x82001FF0, 0x28));
    CHECK(asked.empty());
    // A block that ends exactly at a page end stays on its page.
    pages[0x82002] = 0;
    CHECK(fits(0x82001FD8, 0x28));
    CHECK(asked.size() == 1);
    // An empty block or one past the address space is never asked.
    CHECK(!fits(0x82001000, 0));
    CHECK(!fits(0xFFFFFFF0, 0x28));
    CHECK(asked.empty());
    pages[0xFFFFF] = 3;
    CHECK(fits(0xFFFFFFD8, 0x28));
    CHECK((asked.size() == 1 && asked[0].second == 0xFFFFFFFF));

    // A proof is spent by the replay of the block it names, once.
    GuestBlockProof proof;
    bool            sample = true;
    CHECK(!proof.Take(0x82001000, sample));
    CHECK(!sample);
    proof.Note(0x82001000, false);
    CHECK(!proof.Take(0x82001008, sample));
    CHECK(!proof.Take(0x82001000, sample));
    proof.Note(0x82001000, true);
    CHECK((proof.Take(0x82001000, sample) && sample));
    CHECK(!proof.Take(0x82001000, sample));
    proof.Note(0x82001000, true);
    proof.Clear();
    CHECK(!proof.Take(0x82001000, sample));

    // With the option off, or on over memory that is not the kernel's, the root
    // checks and stores word by word; only the option's words counter moves.
    // A proof held on the root is dropped by the guard with the option on, and by the root's end.
    struct Seen
    {
        bool          option = false, ok = false, refused = false, zeroed = false, rearmed = false, kept = false;
        bool          live = false, guardDropped = false, afterRoot = true;
        std::uint64_t writes = 0;
    };

    const auto drive = [](bool option)
    {
        Seen seen;
        auto config                  = skipConfig();
        config.write                 = writeFixture;
        config.writable              = writableFixture;
        config.dirtyClearBlock       = option;
        config.dirtyClearBlockVerify = 1;
        config.began                 = [&seen](const NativeDrawSubmission&)
        {
            const auto root   = CurrentNativeDrawRoot();
            auto*      memory = const_cast<std::uint8_t*>(root.base);
            seen.option       = root.dirtyClearBlock;
            for (std::uint32_t offset = 0; offset < 0x30; offset += 4)
                store(memory, kGraphics + offset, 0x11111111 + offset);
            store(memory, kGraphics + 0x1C, 7);
            seen.ok           = PreflightDrawDirtyClear(root, kGraphics);
            const auto before = fixtureWrites.load();
            ReplayDrawDirtyClear(root, kGraphics, true);
            seen.writes = fixtureWrites.load() - before;
            seen.zeroed = true;
            for (std::uint32_t offset = 0; offset < 0x28; offset += 4)
                if (offset != 0x18 && offset != 0x1C && load(memory, kGraphics + offset))
                    seen.zeroed = false;
            seen.rearmed = !load(memory, kGraphics + 0x18) && load(memory, kGraphics + 0x1C) == 1;
            seen.kept    = load(memory, kGraphics + 0x28) == 0x11111111 + 0x28 && load(memory, kGraphics + 0x2C) == 0x11111111 + 0x2C;
            // A last word past the memory refuses the whole block.
            seen.refused = !PreflightDrawDirtyClear(root, static_cast<std::uint32_t>(kGuestBytes - 0x20)) && !PreflightDrawDirtyClear(root, kGraphics + 4) && !PreflightDrawDirtyClear(root, 0);
            {
                const DirtyClearProofGuard guard(root);
                detail::NoteDirtyClearProofForTest(kGraphics, true);
                seen.live = detail::DirtyClearProofLive();
            }
            seen.guardDropped = !detail::DirtyClearProofLive();
            // Left held for the root's end to drop.
            detail::NoteDirtyClearProofForTest(kGraphics, false);
        };
        ScopedDispatcher dispatcher(std::move(config));
        static_cast<void>(TakeNativeDrawDirtyClearCounts());
        static_cast<void>(run(NativeDrawHook::IndexedBuffer, 0x8250C768, &dispatcher));
        seen.afterRoot = detail::DirtyClearProofLive();
        return seen;
    };
    for (const bool option : { false, true })
    {
        const auto seen   = drive(option);
        const auto counts = TakeNativeDrawDirtyClearCounts();
        UNSCOPED_INFO(std::format("option {}", option));
        CHECK(seen.option == option);
        CHECK((seen.ok && seen.refused && seen.zeroed && seen.rearmed && seen.kept));
        CHECK(seen.live);
        CHECK(seen.guardDropped == option);
        CHECK(!seen.afterRoot);
        // Ten word stores and the two rearm stores, as before the option.
        CHECK(seen.writes == 12U);
        CHECK((counts.blocks == 0 && counts.words == (option ? 1U : 0U) && counts.mismatches == 0));
    }
}

TEST_CASE("native_draw_dispatch_mode", "[ctest][native-draw-dispatch][timeout-60]")
{
    CHECK(SelectNativeDrawMode(true, false, false) == NativeDrawMode::Strict);
    CHECK(SelectNativeDrawMode(true, false, true) == NativeDrawMode::Skip);
    CHECK(SelectNativeDrawMode(true, true, true) == NativeDrawMode::Census);
    CHECK(SelectNativeDrawMode(false, false, false) == NativeDrawMode::Census);
    CHECK(SelectNativeDrawMode(false, false, true) == NativeDrawMode::Census);
}

TEST_CASE("native_draw_dispatch_resolve_tiling", "[ctest][native-draw-dispatch][timeout-60]")
{
    bool drain = true;
    SECTION("EndTiling drains the queued reader before committing B")
    {
        drain = true;
    }
    SECTION("without a drain the delayed reader observes B")
    {
        drain = false;
    }
    DispatchFixtures fixtures;
    testResolveTilingDrain(drain);
}

// Runs one dirty-replay test with the dispatch fixtures:
//   native-draw-dispatch.dirty <testDrawDirtyReplay | testDrawDirtyPreflight | testDrawDirtyRetainedReaders | testDrawDirtyLaterOriginal>
TEST_CASE("native_draw_dispatch_dirty", "[.][manual][native-draw-dispatch]")
{
    const auto& args = rerevved::tests::CurrentManualArgv();
    REQUIRE(args.argc() == 1);
    DispatchFixtures fixtures;
    if (args[1] == "testDrawDirtyReplay")
        testDrawDirtyReplay();
    else if (args[1] == "testDrawDirtyPreflight")
        testDrawDirtyPreflight();
    else if (args[1] == "testDrawDirtyRetainedReaders")
        testDrawDirtyRetainedReaders();
    else if (args[1] == "testDrawDirtyLaterOriginal")
        testDrawDirtyLaterOriginal();
    else
    {
        UNSCOPED_INFO("an unknown dirty replay test");
        REQUIRE(false);
    }
}

// Replays a scene capture's draw sequence offline:
//   native-draw-dispatch.scene <events.toml> [submissions]
TEST_CASE("native_draw_dispatch_scene", "[.][manual][native-draw-dispatch]")
{
    const auto& args = rerevved::tests::CurrentManualArgv();
    REQUIRE((args.argc() == 1 || args.argc() == 2));
    DispatchFixtures fixtures;
    UNSCOPED_INFO("the scene replay reports a mismatch");
    REQUIRE(replayScene(std::string(args[1]), args.argc() == 2 ? args.argv()[2] : nullptr) == 0);
}

REREVVED_MANUAL_HELPER(nativeDrawDispatchDirty, "native-draw-dispatch.dirty", "native_draw_dispatch_dirty")
REREVVED_MANUAL_HELPER(nativeDrawDispatchScene, "native-draw-dispatch.scene", "native_draw_dispatch_scene")
