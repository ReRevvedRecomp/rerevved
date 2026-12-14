#include "gpu/completion/completion_ledger.h"
#if REREVVED_DEVELOPER
#include "gpu/guest_d3d/original_residue_probe.h"
#endif
#include "gpu/guest_d3d/original_census.h"
#include "gpu/guest_d3d/ring_stubs.h"
#include "helper_commands.hpp"

#include <rex/cvar.h>
#include <rex/ppc/context.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#if REREVVED_DEVELOPER
REXCVAR_DECLARE(bool, native_original_census);
#endif

namespace
{

using namespace rerevved::gpu::guest_d3d;
using namespace rerevved::gpu::guest_d3d::ring_layout;
namespace completion = rerevved::gpu::completion;

using Write = std::pair<std::uint32_t, std::uint32_t>;

// Big-endian guest memory made of mapped regions. Virtual 0x4xxxxxxx maps to
// physical address & 0x1FFFFFFF; every word store is logged in order.
class FakeMemory final : public IRingStubMemory
{
public:
    void Map(std::uint32_t base, std::uint32_t size)
    {
        regions.push_back({ base, std::vector<std::uint8_t>(size) });
    }

    std::optional<std::uint32_t> Read32(std::uint32_t address) override
    {
        reads.emplace_back(4, address);
        std::uint32_t value = 0;
        for (std::uint32_t i = 0; i < 4; ++i)
        {
            const auto byte = Read8(address + i);
            if (!byte)
                return std::nullopt;
            value = (value << 8) | *byte;
        }
        return value;
    }

    std::optional<std::uint8_t> Read8(std::uint32_t address) override
    {
        reads.emplace_back(1, address);
        auto* byte = find(address);
        return byte ? std::optional<std::uint8_t>(*byte) : std::nullopt;
    }

    std::vector<std::pair<unsigned, std::uint32_t>> reads;

    bool Write32(std::uint32_t address, std::uint32_t value) override
    {
        for (std::uint32_t i = 0; i < 4; ++i)
            if (!find(address + i))
                return false;
        for (std::uint32_t i = 0; i < 4; ++i)
            *find(address + i) = static_cast<std::uint8_t>(value >> (24 - 8 * i));
        log.emplace_back(address, value);
        return true;
    }

    bool Write8(std::uint32_t address, std::uint8_t value) override
    {
        auto* byte = find(address);
        if (!byte)
            return false;
        *byte = value;
        log.emplace_back(address, value);
        return true;
    }

    std::optional<std::uint64_t> Exchange64(std::uint32_t address, std::uint64_t value) override
    {
        const auto high = Read32(address);
        const auto low  = Read32(address + 4);
        if ((address & 7) || !high || !low)
            return std::nullopt;
        Write32(address, static_cast<std::uint32_t>(value >> 32));
        Write32(address + 4, static_cast<std::uint32_t>(value));
        return (std::uint64_t(*high) << 32) | *low;
    }

    std::optional<std::uint32_t> Physical(std::uint32_t address) override
    {
        return find(address) ? std::optional<std::uint32_t>(address & 0x1FFFFFFFU) : std::nullopt;
    }

    // [base, base + size) names the same bytes as the mapped addresses from `target`, as the
    // physical views of the title's memory do.
    void Alias(std::uint32_t base, std::uint32_t target, std::uint32_t size)
    {
        aliases.push_back({ base, target, size });
    }

    // A mapped word that cannot be read, or can be read but not written.
    void Hole(std::uint32_t address)
    {
        holes.push_back(address);
    }

    void ReadOnly(std::uint32_t address)
    {
        readOnly.push_back(address);
    }

    bool Writable32(std::uint32_t address) override
    {
        for (std::uint32_t i = 0; i < 4; ++i)
            if (!find(address + i) || std::count(readOnly.begin(), readOnly.end(), address) != 0)
                return false;
        return true;
    }

    std::optional<RingAllocation> Allocation(std::uint32_t address) override
    {
        for (const auto& region : regions)
            if (address >= region.base && address - region.base < region.bytes.size())
                return RingAllocation{ region.base, static_cast<std::uint32_t>(region.bytes.size()) };
        return std::nullopt;
    }

    std::uint32_t Word(std::uint32_t address)
    {
        return Read32(address).value_or(0xDEADDEAD);
    }

    std::uint8_t Byte(std::uint32_t address)
    {
        return Read8(address).value_or(0xEE);
    }

    std::vector<Write> log;

private:
    struct Region
    {
        std::uint32_t             base;
        std::vector<std::uint8_t> bytes;
    };

    struct ViewAlias
    {
        std::uint32_t base, target, size;
    };

    std::uint8_t* find(std::uint32_t address)
    {
        for (const auto hole : holes)
            if (address >= hole && address - hole < 4)
                return nullptr;
        for (const auto& alias : aliases)
            if (address >= alias.base && address - alias.base < alias.size)
                return find(alias.target + (address - alias.base));
        for (auto& region : regions)
            if (address >= region.base && address - region.base < region.bytes.size())
                return &region.bytes[address - region.base];
        return nullptr;
    }

    std::vector<Region>        regions;
    std::vector<ViewAlias>     aliases;
    std::vector<std::uint32_t> holes, readOnly;
};

constexpr std::uint32_t kG       = 0x40001000;
constexpr std::uint32_t kB       = 0x40010000;
constexpr std::uint32_t kS2      = 0x40011000;
constexpr std::uint32_t kSide    = 0x40012000; // an EndTiling side buffer
constexpr std::uint32_t kCell    = 0x40020000; // *0x820009F0 points here; it holds G
constexpr std::uint32_t kFenceF  = 0x11;
constexpr std::uint32_t kMask    = 0x3FFF;
constexpr std::uint32_t kStartAt = 0x2000;
constexpr std::uint32_t kCaller  = 0x82303E40;

constexpr std::uint32_t physical(std::uint32_t address)
{
    return address & 0x1FFFFFFFU;
}

// A device as 0x8269C8E0 leaves it.
std::unique_ptr<FakeMemory> makeDevice()
{
    auto memory = std::make_unique<FakeMemory>();
    memory->Map(kG, kDeviceEnd);
    memory->Map(kB, 0x100);
    memory->Map(kS2, 0x100);
    memory->Map(kSide, 0x100);
    memory->Map(kCell, 0x10);
    memory->Map(0x82000000, 0x1000);
    memory->Map(0x82F9B000, 0x100);
    memory->Write32(kDeviceGlobal, kCell);
    memory->Write32(kCell, kG);
    memory->Write32(kG + kProgressBlock, kB);
    memory->Write32(kG + kScratchBlock, kS2);
    memory->Write32(kG + kRingMask, kMask);
    memory->Write32(kG + kNextFence, kFenceF);
    memory->Write32(kG + kCursor, kStartAt);
    memory->Write32(kG + kCursorLimit, 0x9000);
    memory->Write32(kG + kFenceLow, 0x7);
    memory->Write32(kG + kRingWriteIndex, 0x40);
    memory->Write32(kG + kCoherencyRange, 0);
    memory->Write32(kG + kCoherencyRange + 4, 0xFFFFFFFF);
    memory->log.clear();
    return memory;
}

// The ledger's sink over the fake guest block: physical stores land in the
// same bytes the stubs and the guest read.
class Sink final : public completion::IGuestProgressSink
{
public:
    explicit Sink(FakeMemory& memory)
    : memory(memory)
    {
    }

    bool WritePhysical(std::uint32_t address, std::uint32_t value) override
    {
        writes.emplace_back(address, value);
        return memory.Write32(address | 0x40000000U, value);
    }

    std::optional<std::uint32_t> ReadPhysical(std::uint32_t address) override
    {
        return memory.Read32(address | 0x40000000U);
    }

    completion::InterruptResult RaiseCallbackInterrupt(std::uint32_t cpu) override
    {
        interrupts.emplace_back(cpu, writes.size());
        if (handler)
            handler();
        return completion::InterruptResult::Raised;
    }

    FakeMemory&           memory;
    std::vector<Write>    writes;
    std::function<void()> handler; // the guest's source-1 handler
    // The CPU of each interrupt and how many stores preceded it.
    std::vector<std::pair<std::uint32_t, std::size_t>> interrupts;
};

class Draws final : public completion::IDrawCompletion
{
public:
    completion::DrawFlush FlushThrough(std::uint64_t) override
    {
        return { ++next, false, {} };
    }

    std::uint64_t Completed() const override
    {
        return completed;
    }

    std::uint64_t next = 0, completed = 0;
};

// The stubs' guest block with a ledger on top, as GuestVideoServices runs it.
struct Harness
{
    std::unique_ptr<FakeMemory>  memory = makeDevice();
    Sink                         sink{ *memory };
    Draws                        draws;
    std::vector<std::string>     failed;
    completion::CompletionLedger ledger{ completion::LedgerConfig{ NativeDrawMode::Strict, &sink, &draws, [this](const completion::LedgerFailure& failure)
                                                                   {
                                                                       failed.push_back(failure.detail);
                                                                   } } };
    static constexpr std::uint32_t kRptr = physical(kB) + completion::kReadPointerOffset;

    Harness()
    {
        ledger.BeginRingEpoch();
        ledger.RegisterWriteback(kRptr);
    }

    // What the progress observer records at 0x8269BCA8's entry, before the stub.
    void observeFence()
    {
        ledger.InvalidateState(0x8269BCA8);
        ledger.Fence(physical(kB), memory->Word(kG + kNextFence), memory->Word(kG + kCursor) | (memory->Word(kG + kFenceLow) & 3));
    }

    // What the progress observer records at 0x8269BF40's entry, before the stub.
    void observeCallback(std::uint32_t function, std::uint32_t parameter, std::uint32_t flags, std::optional<std::uint32_t> side = std::nullopt)
    {
        ledger.Callback(physical(kS2), function, parameter, flags, std::nullopt, side);
    }

    // The handler 0x8269B450 clears CPU 2's bit in S2+0.
    void clearCpuBit()
    {
        memory->Write32(kS2 + completion::kScratchMaskOffset, memory->Word(kS2 + completion::kScratchMaskOffset) & ~(1U << kCallbackCpu));
    }

    static constexpr std::uint32_t kCallbackCpu = completion::kCallbackCpu;
};

void layoutCheckClassifiesDevices()
{
    auto memory = makeDevice();
    UNSCOPED_INFO("a seeded device passes");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::Ok);
    UNSCOPED_INFO("the layout check only reads");
    CHECK(memory->log.empty());

    memory->Write32(kCell, 0);
    UNSCOPED_INFO("an unpublished device global is not ready");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::NotReady);
    memory->Write32(kCell, kG + 0x100);
    UNSCOPED_INFO("a device global naming another device mismatches");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::Mismatch);
    memory->Write32(kCell, kG);

    memory->Write32(kG + kProgressBlock, 0);
    UNSCOPED_INFO("an unallocated progress block is not ready");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::NotReady);
    memory->Write32(kG + kProgressBlock, 0x50000000);
    UNSCOPED_INFO("an unmapped progress block mismatches");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::Mismatch);
    memory->Write32(kG + kProgressBlock, kB);

    memory->Write32(kG + kRingMask, 0x3FFE);
    UNSCOPED_INFO("a ring mask that is not 2^n - 1 mismatches");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::Mismatch);
    memory->Write32(kG + kRingMask, kMask);

    memory->Write32(kG + kNextFence, 0x12);
    UNSCOPED_INFO("an even next fence mismatches");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::Mismatch);
    memory->Write32(kG + kNextFence, kFenceF);

    UNSCOPED_INFO("an unmapped device mismatches");
    CHECK(CheckRingLayout(*memory, 0x50000000).verdict == RingLayout::Mismatch);
    UNSCOPED_INFO("the restored device passes again");
    CHECK(CheckRingLayout(*memory, kG).verdict == RingLayout::Ok);
}

void fenceFieldsLeaveTheBlockToTheLedger()
{
    auto memory = makeDevice();
    UNSCOPED_INFO("the fence fields apply");
    bool fieldsStored = false;
    CHECK(ApplyFenceFields(*memory, kG, &fieldsStored));
    const std::vector<Write> cpu{ { kG + kFenceCursorCopy, kStartAt }, { kG + kFenceLowCopy, 0x7 }, { kG + kNextFence, kFenceF + 2 } };
    UNSCOPED_INFO("the emitter's CPU stores in order: G+0x33B8, G+0x33BC, then F + 2");
    CHECK(memory->log == cpu);
    UNSCOPED_INFO("B is not written outside CPU fence mode");
    CHECK((memory->Word(kB + kFenceOffset) == 0 && memory->Word(kB + kFenceCursorOffset) == 0));

    auto cpuMode = makeDevice();
    cpuMode->Write8(kG + kModeHigh, kModeCpuFence);
    cpuMode->log.clear();
    UNSCOPED_INFO("CPU fence mode applies");
    bool stored = false;
    CHECK((ApplyFenceFields(*cpuMode, kG, &stored) && stored));
    const std::vector<Write> cpuFence{
        { kG + kFenceCursorCopy, kStartAt },
        { kG + kFenceLowCopy, 0x7 },
        { kB + kFenceOffset, kFenceF },
        { kB + kFenceCursorOffset, kStartAt | 3 },
        { kG + kNextFence, kFenceF + 2 },
    };
    UNSCOPED_INFO("CPU fence mode stores B+0, then B+4, before F advances, as the original does");
    CHECK(cpuMode->log == cpuFence);

    memory->Write32(kG + kProgressBlock, 0x50000000);
    memory->log.clear();
    UNSCOPED_INFO("an unmapped progress block writes nothing");
    stored = true;
    CHECK((!ApplyFenceFields(*memory, kG, &stored) && memory->log.empty()));
    UNSCOPED_INFO("a refusal before any store leaves the stored flag as it was");
    CHECK(stored);
}

// P1-2: the stubbed fence publishes B only through the ledger's release.
void ledgerReleasesTheStubbedFence()
{
    Harness h;
    h.ledger.BeginDraw(NativeDrawHook::IndexedUp, kCaller);
    h.ledger.FinishDraw(1, NativeDrawHook::IndexedUp, kCaller, std::nullopt);
    h.observeFence();
    UNSCOPED_INFO("the stub applies the fence fields");
    bool stored = false;
    CHECK(ApplyFenceFields(*h.memory, kG, &stored));
    UNSCOPED_INFO("F advances at once, as the emitter's CPU store does");
    CHECK(h.memory->Word(kG + kNextFence) == kFenceF + 2);
    h.ledger.Kick(h.memory->Word(kG + kRingWriteIndex));
    h.ledger.Pump();
    UNSCOPED_INFO("B+0 holds while the draw before the fence has not completed");
    CHECK((h.sink.writes.empty() && h.memory->Word(kB + kFenceOffset) == 0));

    h.draws.completed = 1;
    UNSCOPED_INFO("the span releases once its host work completes");
    CHECK(h.ledger.Pump());
    const std::vector<Write> expected{
        { physical(kB) + completion::kCursorOffset, kStartAt | 3 },
        { physical(kB) + completion::kFenceOffset, kFenceF },
        { Harness::kRptr, 0x40 },
    };
    UNSCOPED_INFO("release stores B+4, then B+0, then RPTR");
    CHECK(h.sink.writes == expected);
    UNSCOPED_INFO("the guest sees fence F in B+0");
    CHECK(h.memory->Word(kB + kFenceOffset) == kFenceF);
    UNSCOPED_INFO("the stubbed fence is no ledger failure");
    CHECK(h.failed.empty());
}

// P2-3: the stubbed callback's S2 stores, CPU-2 dispatch and retirement.
void ledgerRunsTheStubbedCallback()
{
    Harness             h;
    const std::uint32_t function = 0x826AC020, parameter = 0x1234;
    h.observeCallback(function, parameter, 0);
    UNSCOPED_INFO("the stub returns the cursor past 37 dwords");
    CHECK(CallbackCursor(*h.memory, kG, 0x3000, 0) == 0x3000 + 148);
    UNSCOPED_INFO("the callback stub writes nothing");
    CHECK(h.memory->log.empty());

    bool seenAtInterrupt = false;
    h.sink.handler       = [&]
    {
        seenAtInterrupt = h.memory->Word(kS2 + completion::kScratchCallbackOffset) == function &&
                          h.memory->Word(kS2 + completion::kScratchParameterOffset) == parameter &&
                          h.memory->Word(kS2 + completion::kScratchMaskOffset) == completion::kCallbackMask;
        h.clearCpuBit();
    };
    h.ledger.Kick(0x40);
    UNSCOPED_INFO("the callback span releases");
    CHECK(h.ledger.Pump());
    UNSCOPED_INFO("S2+0x10, S2+0x14 and S2+0 hold the callback when the handler runs");
    CHECK(seenAtInterrupt);
    UNSCOPED_INFO("one source-1 interrupt on CPU 2, after the three slot stores");
    CHECK((h.sink.interrupts.size() == 1 && h.sink.interrupts[0].first == completion::kCallbackCpu && h.sink.interrupts[0].second == 3));
    const std::vector<Write> expected{
        { physical(kS2) + completion::kScratchCallbackOffset, function },
        { physical(kS2) + completion::kScratchParameterOffset, parameter },
        { physical(kS2) + completion::kScratchMaskOffset, completion::kCallbackMask },
        { physical(kS2) + completion::kScratchCallbackOffset, completion::kRetiredCallback },
        { Harness::kRptr, 0x40 },
    };
    UNSCOPED_INFO("the slot is retired with 0x0BADF00D once S2+0 clears, before RPTR");
    CHECK(h.sink.writes == expected);
    UNSCOPED_INFO("the guest sees the retired slot");
    CHECK(h.memory->Word(kS2 + completion::kScratchCallbackOffset) == 0x0BADF00D);
}

// P1-3: Fallback retains the callback already observed by the ledger.
void fallbackStillProducesTheCallback()
{
    Harness h;
    h.observeCallback(0x826A8BE8, 0x55, 0);
    h.memory->Write32(kCell, 0);
    h.memory->log.clear();
    UNSCOPED_INFO("an unreadable emitter state falls back to Original");
    CHECK(!CallbackCursor(*h.memory, kG, 0x3000, 0));
    h.memory->Write32(kCell, kG);
    h.sink.handler = [&]
    {
        h.clearCpuBit();
    };
    h.ledger.Kick(0x40);
    UNSCOPED_INFO("the fallback's callback is raised once");
    CHECK((h.ledger.Pump() && h.sink.interrupts.size() == 1));
    UNSCOPED_INFO("the fallback's callback writes and retires its slot");
    CHECK((h.memory->Word(kS2 + completion::kScratchParameterOffset) == 0x55 && h.memory->Word(kS2 + completion::kScratchCallbackOffset) == 0x0BADF00D));
}

// The guest's flip callback satisfies the pre-swap ledger's retirement wait.
void flipWaitsAreSatisfied()
{
    Harness             h;
    const std::uint32_t flip = physical(kS2) + completion::kScratchFlipOffset;
    h.ledger.ScratchWrite(flip, 1, 0x826A419C);
    h.ledger.GpuWait(flip, 1, 0x826A419C);
    h.observeCallback(kFlipCallback, 0x115, 0);
    h.ledger.GpuWait(flip, 0, 0x826A42BC);
    // 0x826A3FB8 and the vblank dequeue retire the flip by clearing S2+4.
    h.sink.handler = [&]
    {
        h.memory->Write32(kS2 + completion::kScratchFlipOffset, 0);
        h.clearCpuBit();
    };
    h.ledger.Kick(0x40);
    for (int i = 0; i < 4; ++i)
        h.ledger.Pump();
    UNSCOPED_INFO("the flip span releases");
    CHECK((h.sink.interrupts.size() == 1 && h.ledger.Snapshot().spansReleased == 1 && !h.ledger.Snapshot().pending));
    UNSCOPED_INFO("the flip request is retired");
    CHECK(h.memory->Word(kS2 + completion::kScratchFlipOffset) == 0);
    UNSCOPED_INFO("SCRATCH_REG1 = 1 is stored first");
    CHECK((!h.sink.writes.empty() && h.sink.writes.front() == Write(flip, 1)));
    UNSCOPED_INFO("the flip is no ledger failure");
    CHECK(h.failed.empty());
}

// EndTiling joins submit's side buffer; callback wakes G+0x2B00's owner.
void workerKickThroughDirectSubmit()
{
    Harness h;
    h.observeCallback(0x826AC020, 0x77, 0x04000007, physical(kSide));
    UNSCOPED_INFO("the submit publishes through a kick");
    CHECK(ClassifyPublisher(*h.memory, kG) == PublisherPath::Kick);
    UNSCOPED_INFO("the direct submit raises G+0x2B00 by r7");
    CHECK((RaiseForDirectSubmit(*h.memory, kG, 1) && h.memory->Word(kG + kWorkerPending) == 1));
    h.ledger.DirectSubmit(physical(kSide), 0x20);
    h.ledger.Kick(0x40);
    h.sink.handler = [&]
    {
        // The worker kick runs the tiles and releases the ring.
        h.memory->Write32(kG + kWorkerPending, 0);
        h.clearCpuBit();
    };
    UNSCOPED_INFO("the worker-kick callback is raised once");
    CHECK((h.ledger.Pump() && h.sink.interrupts.size() == 1));
    UNSCOPED_INFO("the drain's wait for G+0x2B00 ends");
    CHECK(h.memory->Word(kG + kWorkerPending) == 0);
    UNSCOPED_INFO("the side buffer's callback is attributed");
    CHECK(h.failed.empty());
    UNSCOPED_INFO("an idle worker submits directly without a raise");
    CHECK((RaiseForDirectSubmit(*h.memory, kG, 0) && h.memory->Word(kG + kWorkerPending) == 0));
    h.memory->Write32(kG + kWorkerPending, 1);
    UNSCOPED_INFO("a busy worker defers to Original");
    CHECK(!RaiseForDirectSubmit(*h.memory, kG, 0));
}

// P2-1: Stub failure leaves the ledger as sole writer of pending callbacks.
void recoveryKeepsOneWriter()
{
    class Services final : public IRingStubServices
    {
    public:
        void Kick(std::uint32_t) override
        {
            ++kicks;
        }

        int kicks = 0;
    };

    Harness h;
    auto    services = std::make_shared<Services>();
    PublishRingStubServices(services);
    h.observeCallback(0x826A8BE8, 0x66, 0);
    DisableRingStubs("test mismatch");
    DisableRingStubs("second mismatch");
    UNSCOPED_INFO("a mismatch stops the stubs");
    CHECK(!ringStubsActive.load());
    h.sink.handler = [&]
    {
        h.clearCpuBit();
    };
    h.ledger.Kick(0x40);
    UNSCOPED_INFO("the pending callback is raised once after recovery");
    CHECK((h.ledger.Pump() && h.sink.interrupts.size() == 1));
    std::size_t slotStores = 0;
    for (const auto& [address, value] : h.sink.writes)
        slotStores += address == physical(kS2) + completion::kScratchCallbackOffset ? 1 : 0;
    UNSCOPED_INFO("one slot store and one retirement, from the ledger alone");
    CHECK(slotStores == 2);
    WithdrawRingStubServices();
}

void helpersMirrorTheOriginals()
{
    auto memory = makeDevice();
    UNSCOPED_INFO("the ring wait returns the masked end");
    CHECK(RingSpaceWait(*memory, kG, 0x3FF0, 0x20) == 0x10);

    UNSCOPED_INFO("the publication fences and kicks");
    CHECK(ClassifyPublish(*memory, kG) == PublishBranch::Submit);
    memory->Write8(kG + kModeHigh, kModeRingStarved);
    UNSCOPED_INFO("a starved ring takes the tail");
    CHECK(ClassifyPublish(*memory, kG) == PublishBranch::Starved);
    memory->Write8(kG + kModeHigh, 0);
    memory->Write8(kG + kModeLow, kModeLowRecording);
    UNSCOPED_INFO("recording takes the command buffer list");
    CHECK(ClassifyPublish(*memory, kG) == PublishBranch::Recording);
    memory->Write8(kG + kModeLow, 0);
    memory->Write32(kG + kTiling, 1);
    UNSCOPED_INFO("tiling takes the segment list");
    CHECK(ClassifyPublish(*memory, kG) == PublishBranch::Tiling);
    UNSCOPED_INFO("the flush skips coherency while tiling");
    CHECK(!TakeCoherency(*memory, kG));
    memory->Write32(kG + kTiling, 0);

    auto none = TakeCoherency(*memory, kG);
    UNSCOPED_INFO("an empty range emits no barrier");
    CHECK((none && !none->range && !none->extra));
    memory->Write32(kG + kCoherencyRange, 0x00100000);
    memory->Write32(kG + kCoherencyRange + 4, 0x00200000);
    memory->Write8(kG + kModeExtra, kModeExtraCoherent);
    auto both = TakeCoherency(*memory, kG);
    UNSCOPED_INFO("a pending range and the extra bit emit both barriers");
    CHECK((both && both->range && both->extra));
    UNSCOPED_INFO("the range is swapped empty");
    CHECK((memory->Word(kG + kCoherencyRange) == 0 && memory->Word(kG + kCoherencyRange + 4) == 0xFFFFFFFF));

    UNSCOPED_INFO("no CPU fence switch while 0x82F9B0A4 is zero");
    CHECK(!CpuFenceSwitch(*memory, kG));
    memory->Write32(kCpuFenceGlobal, 1);
    UNSCOPED_INFO("the switch waits for F - 2");
    CHECK(CpuFenceSwitch(*memory, kG) == kFenceF - 2);
    UNSCOPED_INFO("then sets CPU fence mode");
    CHECK((SetCpuFenceMode(*memory, kG) && memory->Byte(kG + kModeHigh) == kModeCpuFence));
    UNSCOPED_INFO("the switch happens once");
    CHECK(!CpuFenceSwitch(*memory, kG));
    UNSCOPED_INFO("CPU fence mode publishes nothing without a sink");
    CHECK(ClassifyPublisher(*memory, kG) == PublisherPath::Silent);
    memory->Write8(kG + kModeHigh, 0);
    memory->Write32(kG + kRingCallback, 0x82000100);
    UNSCOPED_INFO("a ring callback runs the publisher as Original");
    CHECK(ClassifyPublisher(*memory, kG) == PublisherPath::Original);
    UNSCOPED_INFO("a ring callback runs the direct writer as Original");
    CHECK(!DirectWriterIsStubbed(*memory, kG, 0x826AB3B0));
    memory->Write32(kG + kRingCallback, 0);
    UNSCOPED_INFO("the replay path's direct writer is stubbed");
    CHECK(DirectWriterIsStubbed(*memory, kG, 0x826AB3B0));
    UNSCOPED_INFO("ring initialization keeps the direct writer");
    CHECK(!DirectWriterIsStubbed(*memory, kG, kRingInitWriterReturn));

    UNSCOPED_INFO("the cursor is within the limit");
    CHECK(CursorPastLimit(*memory, kG) == false);
    memory->Write32(kG + kCursor, 0x9004);
    UNSCOPED_INFO("a cursor past the limit flushes first");
    CHECK(CursorPastLimit(*memory, kG) == true);
}

void diagnosticOutputsPreserveHelperOperations()
{
    for (bool cpu : { false, true })
        for (std::uint32_t pending : { 0U, 7U })
            for (std::uint32_t raise : { 0U, 3U })
            {
                auto plain    = makeDevice();
                auto observed = makeDevice();
                for (auto* memory : { plain.get(), observed.get() })
                {
                    memory->Write8(kG + kModeHigh, cpu ? 2 : 0);
                    memory->Write32(kG + kRingCallback, cpu ? 0x82601234 : 0);
                    memory->Write32(kG + kWorkerPending, pending);
                    memory->log.clear();
                    memory->reads.clear();
                }
                PublishDiagnostic   publish;
                PublisherDiagnostic publisher;
                RaiseDiagnostic     raised;
                UNSCOPED_INFO("Publish diagnostic preserves result and valid zeros");
                CHECK((ClassifyPublish(*plain, kG) == ClassifyPublish(*observed, kG, &publish) && publish.valid == 7 && publish.branch == PublishBranch::Submit));
                UNSCOPED_INFO("Publisher diagnostic preserves CPU callback precedence");
                CHECK((ClassifyPublisher(*plain, kG) == ClassifyPublisher(*observed, kG, &publisher) && publisher.valid == 7 && publisher.path == (cpu ? PublisherPath::Silent : PublisherPath::Kick)));
                const bool expected = pending == 0;
                UNSCOPED_INFO("Raise diagnostic preserves served/refused result");
                CHECK((RaiseForDirectSubmit(*plain, kG, raise) == expected && RaiseForDirectSubmit(*observed, kG, raise, &raised) == expected));
                UNSCOPED_INFO("Raise diagnostic describes the actual single store");
                CHECK((raised.pendingValid && raised.pending == pending && raised.attemptedWrite == (pending == 0 && raise != 0) && raised.writeSucceeded == raised.attemptedWrite));
                UNSCOPED_INFO("null/present diagnostic has identical read order and store attempts");
                CHECK((plain->reads == observed->reads && plain->log == observed->log && plain->log.size() == (pending == 0 && raise != 0 ? 1U : 0U)));
            }
}

// EndTiling helpers against the generated 0x826AC218.
void endTilingHelpersMirrorTheOriginal()
{
    auto memory = makeDevice();
    memory->Write32(kG + kTiling, 1);
    memory->Write32(kG + kCoherencyRange, 0x00100000);
    memory->Write32(kG + kCoherencyRange + 4, 0x00200000);
    UNSCOPED_INFO("the flush still skips coherency while tiling");
    CHECK(!TakeCoherency(*memory, kG));
    auto range = SwapCoherency(*memory, kG);
    UNSCOPED_INFO("EndTiling swaps the pending range while tiling");
    CHECK((range && range->range && !range->extra));
    UNSCOPED_INFO("the range is swapped empty");
    CHECK((memory->Word(kG + kCoherencyRange) == 0 && memory->Word(kG + kCoherencyRange + 4) == 0xFFFFFFFF));

    UNSCOPED_INFO("no tiled list passes 0");
    CHECK(EndTilingCallbackParameter(*memory, kG) == 0U);
    memory->Write32(kG + kTileList, 0xE0010000);
    UNSCOPED_INFO("the list head passes its guest translation plus 0xC0000000");
    CHECK(EndTilingCallbackParameter(*memory, kG) == 0xC0011000U);

    UNSCOPED_INFO("the callback buffer is submitted outside CPU fence mode");
    CHECK(EndTilingSubmitsCallback(*memory, kG) == true);
    memory->Write8(kG + kModeHigh, kModeCpuFence);
    UNSCOPED_INFO("CPU fence mode without a sink skips it");
    CHECK(EndTilingSubmitsCallback(*memory, kG) == false);
    memory->Write32(kG + kCpuFenceSink, 0x82000100);
    UNSCOPED_INFO("a sink submits it in CPU fence mode");
    CHECK(EndTilingSubmitsCallback(*memory, kG) == true);

    memory->Write32(kG + kTilingNext, 1);
    memory->log.clear();
    UNSCOPED_INFO("EndTiling clears G+0x33B0 and G+0x33B4 and nothing else");
    CHECK((EndTilingState(*memory, kG) && memory->Word(kG + kTiling) == 0 && memory->Word(kG + kTilingNext) == 0 && memory->log.size() == 2));
}

static_assert(CommandBufferPhysical(0xE0010000) == 0x00011000 && CommandBufferPhysical(0xA0010000) == 0x00010000 &&
                  CommandBufferPhysical(0x40012000) == 0x00012000,
              "the 0xE0000000 view is offset by 0x1000");
static_assert(CallbackEmitterDwords(NormalizeCallbackFlags(0x04000006 | 1)) == 35 && 35 <= kEndTilingCallbackDwords,
              "EndTiling's callback writes 35 dwords into its 148-dword reservation");

static_assert(CallbackEmitterDwords(6) == 37, "default flags write 37 dwords, 148 bytes");
static_assert(CallbackEmitterDwords(2) == 29 && CallbackEmitterDwords(3) == 27, "interrupt with and without the idle wait");
static_assert(CallbackEmitterDwords(4) == 8 && CallbackEmitterDwords(7) == 35, "retire wait alone and with all bits");
static_assert(NormalizeCallbackFlags(0) == 6 && NormalizeCallbackFlags(1) == 7 && NormalizeCallbackFlags(2) == 2, "flag normalization");
static_assert(RingStubEntry(0x8269C588) && RingStubEntry(0x8269B2A0) && RingStubEntry(0x826AC020) && !RingStubEntry(0x8269C400) &&
                  !RingStubEntry(0x826A4638),
              "route wrappers that dispatch stubs");

void preSwapPlansTheFlip()
{
    auto memory = makeDevice();
    memory->Write32(kG + kSwapFlags, 0x15U << 23);
    memory->Write32(kG + kSwapInterval, 1);
    auto plan = PlanPreSwap(*memory, kG, 0);
    UNSCOPED_INFO("interval 1 is code 1 with the swap flag bits");
    CHECK((plan && plan->parameter == 0x115 && plan->interval == 1));
    memory->Write32(kG + kSwapInterval, 2);
    plan = PlanPreSwap(*memory, kG, 0x40050000);
    UNSCOPED_INFO("interval 2 is code 2 joined with the flip address");
    CHECK((plan && plan->parameter == (0x40050000 | 0x215)));
    memory->Write32(kG + kSwapInterval, 4);
    plan = PlanPreSwap(*memory, kG, 0);
    UNSCOPED_INFO("interval 4 is code 3");
    CHECK((plan && plan->parameter == 0x315 && plan->interval == 3));
    memory->Write32(kG + kSwapInterval, 0x80000000);
    plan = PlanPreSwap(*memory, kG, 0);
    UNSCOPED_INFO("the immediate interval is code 0");
    CHECK((plan && plan->parameter == 0x015 && plan->interval == 0));
    static_assert(LateFlipWithoutWait(0x40050000 | 0x215) == (0x40050000 | 0x264) && LateFlipWithoutWait(0x07F) == 0x064, "only the threshold changes");
    std::string refusal;
    memory->Write32(kG + kSwapInterval, 3);
    UNSCOPED_INFO("an unknown interval is refused");
    CHECK((!PlanPreSwap(*memory, kG, 0, &refusal) && !refusal.empty()));
    memory->Write32(kG + kSwapInterval, 1);
    memory->Write32(kG + kTimingMode, 2);
    UNSCOPED_INFO("timestamp mode 2 is refused");
    CHECK(!PlanPreSwap(*memory, kG, 0));
    memory->log.clear();
    UNSCOPED_INFO("only the pre-swap mode bit is written");
    CHECK((FinishPreSwap(*memory, kG) && memory->Byte(kG + kModeHigh) == kModePreSwapDone && memory->log.size() == 1));
}

void countsFormatTimingFields()
{
    (void)TakeRingStubCounts();
    CountRingStub(RingStub::Fence, true);
    CountRingStub(RingStub::Fence, true);
    CountRingStub(RingStub::DirectWriter, false);
    CountRingStub(RingStub::RingWait, true);
    CountRingStub(RingStub::TilingEnd, true);
    CountRingStub(RingStub::TilingTokens, false);
    const auto fields = FormatRingStubCounts(TakeRingStubCounts());
    UNSCOPED_INFO("timing fields: " + fields);
    CHECK(fields == " stub_direct_writer_original=1 stub_ring_wait=1 stub_fence=2 tiling_end=1 tiling_tokens_original=1");
    UNSCOPED_INFO("a take resets the counts");
    CHECK(FormatRingStubCounts(TakeRingStubCounts()).empty());
}

void servicesGateTheStubs()
{
    class Services final : public IRingStubServices
    {
    public:
        void Kick(std::uint32_t) override
        {
        }
    };

    // The linked ring stub hooks register the runner at startup, so the
    // unregistered state is checked in a child that clears it first.
    UNSCOPED_INFO("without a registered runner nothing is stubbed");
    CHECK(rerevved::tests::RunHelperChild("ring-stubs.no-runner") == 0);
    UNSCOPED_INFO("native_ring_stubs defaults to on");
    CHECK(RingStubsRequested());
    UNSCOPED_INFO("nothing is published before the services start");
    CHECK(!RingStubsPublished());
    auto services = std::make_shared<Services>();
    PublishRingStubServices(services);
    UNSCOPED_INFO("publication activates the stubs");
    CHECK((ringStubsActive.load() && RingStubsPublished() && CurrentRingStubServices() == services));
    DisableRingStubs("test mismatch");
    UNSCOPED_INFO("a mismatch withdraws the stubs from the consumes too");
    CHECK(!RingStubsPublished());
    WithdrawRingStubServices();
    UNSCOPED_INFO("withdrawal clears the services");
    CHECK((!ringStubsActive.load() && !RingStubsPublished() && !CurrentRingStubServices()));
}

#if REREVVED_DEVELOPER

// native_ring_consume_publish: the planners and ordered stores, against values worked
// out by hand from the generated instructions of 0x8269C400 and 0x8269BD98.
constexpr std::uint32_t kRing = 0x40030000; // command buffer dwords
constexpr std::uint32_t kList = 0x40040000; // tiled segment list storage

std::unique_ptr<FakeMemory> makeConsumeDevice()
{
    auto memory = makeDevice();
    memory->Map(kRing, 0x2000);
    memory->Map(kList, 0x1000);
    memory->Map(0xE0000000, 0x1000);
    return memory;
}

void setPublishFields(FakeMemory& memory, std::uint32_t cursor, std::uint32_t start)
{
    memory.Write32(kG + kCursor, cursor);
    memory.Write32(kG + kTailStart, start);
    memory.log.clear();
    memory.reads.clear();
}

bool readAddress(const FakeMemory& memory, std::uint32_t address)
{
    return std::any_of(memory.reads.begin(),
                       memory.reads.end(),
                       [&](const auto& read)
                       {
                           return read.second == address;
                       });
}

void publishPlanSubmitAndStarved()
{
    auto memory = makeConsumeDevice();
    setPublishFields(*memory, kRing + 0x108, kRing + 0x100);
    PublishConsumePlan plan;
    UNSCOPED_INFO("submit plan: no refusal");
    CHECK(PlanPublishConsume(*memory, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::None);
    UNSCOPED_INFO("submit plan: C, S, R = C + 4 and A(S)");
    CHECK((plan.cursor == kRing + 0x108 && plan.start == kRing + 0x100 && plan.next == std::uint64_t{ kRing } + 0x10C && plan.physical == 0x30100));
    UNSCOPED_INFO("submit plan: reads no list word");
    CHECK((!readAddress(*memory, kG + kListEnd) && !readAddress(*memory, kG + kListLimit)));
    UNSCOPED_INFO("planning writes nothing");
    CHECK(memory->log.empty());
    // The 0xE0000000 view adds the remap page: A = 0x100 + 0x1000.
    setPublishFields(*memory, 0xE0000108, 0xE0000100);
    UNSCOPED_INFO("starved plan: A(S) includes the view adjustment");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Starved, plan) == RingConsumeRefusal::None && plan.physical == 0x1100));
}

void publishPlanTilingCounts()
{
    auto               memory = makeConsumeDevice();
    PublishConsumePlan plan;
    // q = S32(U32(R - S)) >> 2: R - S = 0x30, q = 12.
    setPublishFields(*memory, kRing + 0x2C, kRing);
    memory->Write32(kG + kListEnd, kList);
    memory->Write32(kG + kListLimit, kList + 0x100);
    memory->reads.clear();
    UNSCOPED_INFO("tiling plan: q = 12 with the list words");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::None && plan.count == 12 && plan.listEnd == kList && plan.listLimit == kList + 0x100 && !plan.growth));
    // Negative q is an arithmetic shift: R - S = -12, q = -3.
    setPublishFields(*memory, kRing + 0x100, kRing + 0x110);
    UNSCOPED_INFO("tiling plan: negative q is an arithmetic shift");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::None && plan.count == -3));
    // q = 0: no list read at all, even when the list words are gone.
    setPublishFields(*memory, kRing + 0x2C, kRing + 0x30);
    memory->Hole(kG + kListEnd);
    memory->Hole(kG + kListLimit);
    memory->reads.clear();
    UNSCOPED_INFO("tiling plan: q zero needs no list storage");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::None && plan.count == 0));
    UNSCOPED_INFO("tiling plan: q zero reads no list word");
    CHECK((!readAddress(*memory, kG + kListEnd) && !readAddress(*memory, kG + kListLimit)));
    // q != 0 refuses without them.
    setPublishFields(*memory, kRing + 0x2C, kRing);
    UNSCOPED_INFO("tiling plan: unreadable list head refuses");
    CHECK(PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::ListHead);
}

void publishPlanTilingGrowth()
{
    auto               memory = makeConsumeDevice();
    PublishConsumePlan plan;
    setPublishFields(*memory, kRing + 0x2C, kRing);
    memory->Write32(kG + kListEnd, kList + 0x10);
    // E + 8 == limit is not growth; E + 8 > limit is.
    memory->Write32(kG + kListLimit, kList + 0x18);
    UNSCOPED_INFO("tiling plan: E + 8 at the limit does not grow");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::None && !plan.growth));
    memory->Write32(kG + kListLimit, kList + 0x17);
    UNSCOPED_INFO("tiling plan: E + 8 past the limit grows");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::None && plan.growth));
    // The growth helper returns its own destination, so E's storage is not required.
    memory->ReadOnly(kList + 0x10);
    UNSCOPED_INFO("tiling plan: growth needs no storage at the old E");
    CHECK(PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::None);
    memory->Write32(kG + kListLimit, kList + 0x100);
    UNSCOPED_INFO("tiling plan: an unwritable E refuses without growth");
    CHECK(PlanPublishConsume(*memory, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::ListStorage);
}

void publishPlanRefusals()
{
    auto               memory = makeConsumeDevice();
    PublishConsumePlan plan;
    setPublishFields(*memory, kRing + 0x2C, kRing);
    UNSCOPED_INFO("plan: the recording variant is refused");
    CHECK(PlanPublishConsume(*memory, kG, PublishBranch::Recording, plan) == RingConsumeRefusal::Recording);
    UNSCOPED_INFO("plan: an unclassified branch is refused as possible recording");
    CHECK(PlanPublishConsume(*memory, kG, PublishBranch::Unreadable, plan) == RingConsumeRefusal::Unclassified);
    memory->Hole(kG + kCursor);
    UNSCOPED_INFO("plan: unreadable C");
    CHECK(PlanPublishConsume(*memory, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::Cursor);
    auto start = makeConsumeDevice();
    start->Hole(kG + kTailStart);
    UNSCOPED_INFO("plan: unreadable S");
    CHECK(PlanPublishConsume(*start, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::Start);
    auto limit = makeConsumeDevice();
    limit->Hole(kG + kCursorLimit);
    UNSCOPED_INFO("plan: unreadable limit");
    CHECK(PlanPublishConsume(*limit, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::Limit);
    auto tail = makeConsumeDevice();
    tail->ReadOnly(kG + kTailStart);
    UNSCOPED_INFO("plan: unwritable G+0x3A50");
    CHECK(PlanPublishConsume(*tail, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::TailStorage);
    auto cursor = makeConsumeDevice();
    cursor->ReadOnly(kG + kCursor);
    UNSCOPED_INFO("plan: unwritable G+0x30");
    CHECK(PlanPublishConsume(*cursor, kG, PublishBranch::Starved, plan) == RingConsumeRefusal::TailStorage);
    auto list = makeConsumeDevice();
    list->Write32(kG + kTailStart, kRing);
    list->Write32(kG + kCursor, kRing + 0x2C);
    list->Write32(kG + kListEnd, kList);
    list->Hole(kG + kListLimit);
    UNSCOPED_INFO("plan: unreadable list limit");
    CHECK(PlanPublishConsume(*list, kG, PublishBranch::Tiling, plan) == RingConsumeRefusal::ListLimit);

    // The Submit branch's fence would complete on the CPU ahead of the host draws, so the
    // plan refuses it; the branches that emit no fence are unaffected.
    auto cpu = makeConsumeDevice();
    setPublishFields(*cpu, kRing + 0x2C, kRing);
    cpu->Write8(kG + kModeHigh, kModeCpuFence);
    UNSCOPED_INFO("plan: CPU fence mode refuses the Submit branch");
    CHECK(PlanPublishConsume(*cpu, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::CpuFence);
    UNSCOPED_INFO("plan: CPU fence mode leaves Starved alone");
    CHECK(PlanPublishConsume(*cpu, kG, PublishBranch::Starved, plan) == RingConsumeRefusal::None);
    cpu->Write32(kG + kCpuFenceSink, 0x82600110);
    UNSCOPED_INFO("plan: a sink keeps the fence off the CPU path");
    CHECK(PlanPublishConsume(*cpu, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::None);

#if REREVVED_DEVELOPER
    // Each Submit refusal reports its own R1 reason.
    UNSCOPED_INFO("refusal reasons: lock, token, wrap and list storage have their own");
    CHECK((SubmitRefusalResidueReason(RingConsumeRefusal::PendingUnwritable) == OriginalResidueReason::RaiseWriteFailed && SubmitRefusalResidueReason(RingConsumeRefusal::LockStorage) == OriginalResidueReason::LockStorage &&
           SubmitRefusalResidueReason(RingConsumeRefusal::TokenStorage) == OriginalResidueReason::TokenStorage && SubmitRefusalResidueReason(RingConsumeRefusal::TokenWrap) == OriginalResidueReason::TokenWrap &&
           SubmitRefusalResidueReason(RingConsumeRefusal::ListLink) == OriginalResidueReason::ListStorage));
#endif
}

void publishTailMatchesTheOriginal()
{
    auto memory = makeConsumeDevice();
    memory->Write32(kG + kCursorLimit, kRing + 0x1000);
    memory->log.clear();
    // The deferred Submit return P + 0x10 = kRing + 0x144 aligns to 0x160; G+0x3A50 is
    // stored first and G+0x30 = a - 4 second.
    UNSCOPED_INFO("tail: in-limit return stores");
    CHECK(StorePublishTail(*memory, kG, std::uint64_t{ kRing } + 0x144) == PublishTail::Stored);
    UNSCOPED_INFO("tail: G+0x3A50 = a then G+0x30 = a - 4");
    CHECK(memory->log == std::vector<Write>{ { kG + kTailStart, kRing + 0x160 }, { kG + kCursor, kRing + 0x15C } });
    memory->log.clear();
    UNSCOPED_INFO("tail: direct return stores");
    CHECK(StorePublishTail(*memory, kG, std::uint64_t{ kRing } + 0x134) == PublishTail::Stored);
    UNSCOPED_INFO("tail: direct return aligns to 0x140");
    CHECK(memory->log == std::vector<Write>{ { kG + kTailStart, kRing + 0x140 }, { kG + kCursor, kRing + 0x13C } });
    // Past the limit only G+0x30 = r28 - 4 is stored.
    memory->Write32(kG + kCursorLimit, kRing + 0x100);
    memory->log.clear();
    UNSCOPED_INFO("tail: a return past the limit rolls over");
    CHECK(StorePublishTail(*memory, kG, std::uint64_t{ kRing } + 0x144) == PublishTail::Rollover);
    UNSCOPED_INFO("tail: rollover stores only G+0x30 = r28 - 4");
    CHECK(memory->log == std::vector<Write>{ { kG + kCursor, kRing + 0x140 } });
    // The 32-bit wrap: 0xFFFFFFF1 + 0x1F is 0x10 at 32 bits and aligns to 0.
    memory->Write32(kG + kCursorLimit, 0x9000);
    memory->log.clear();
    UNSCOPED_INFO("tail: the aligned sum wraps at 32 bits");
    CHECK((StorePublishTail(*memory, kG, 0xFFFFFFF1ULL) == PublishTail::Stored && memory->log == std::vector<Write>{ { kG + kTailStart, 0 }, { kG + kCursor, 0xFFFFFFFC } }));
    // The high half of the full-width return never reaches the stores.
    memory->log.clear();
    UNSCOPED_INFO("tail: full-width high bits are dropped");
    CHECK((StorePublishTail(*memory, kG, 0xABCD000000000040ULL) == PublishTail::Stored && memory->log == std::vector<Write>{ { kG + kTailStart, 0x40 }, { kG + kCursor, 0x3C } }));
    memory->Hole(kG + kCursorLimit);
    memory->log.clear();
    UNSCOPED_INFO("tail: an unreadable limit stores nothing");
    CHECK((StorePublishTail(*memory, kG, 0x40) == PublishTail::Failed && memory->log.empty()));
}

void tilingSegmentStoresInOrder()
{
    auto memory = makeConsumeDevice();
    memory->log.clear();
    UNSCOPED_INFO("segment: stores succeed");
    CHECK(StoreTilingSegment(*memory, kG, kList + 0x10, 0x30100, 12));
    UNSCOPED_INFO("segment: A(S) at E+4, the token at E, then E+8 at G+0x3440");
    CHECK(memory->log == std::vector<Write>{ { kList + 0x14, 0x30100 }, { kList + 0x10, 0x8100000C }, { kG + kListEnd, kList + 0x18 } });
    // The guest token is not masked to 24 bits; the ledger's record is.
    memory->log.clear();
    UNSCOPED_INFO("segment: the guest token keeps the high bits of q");
    CHECK((StoreTilingSegment(*memory, kG, kList, 0x30100, 0x7E000005) && memory->log[1] == Write{ kList, 0xFF000005 }));
    memory->log.clear();
    UNSCOPED_INFO("segment: a negative q stores its two's complement");
    CHECK((StoreTilingSegment(*memory, kG, kList, 0x30100, -3) && memory->log[1] == Write{ kList, 0xFFFFFFFD }));
    memory->Hole(kList + 4);
    memory->log.clear();
    UNSCOPED_INFO("segment: a failed first store stops the sequence");
    CHECK((!StoreTilingSegment(*memory, kG, kList, 0x30100, 12) && memory->log.empty()));
}

void submitPlanRefusals()
{
    auto                memory = makeConsumeDevice();
    const std::uint32_t token  = kRing + 0x200;
    // Entry N zero needs only N to be writable: the lock, token and list may be absent.
    UNSCOPED_INFO("submit plan: entry N zero needs only N");
    CHECK(PlanSubmitConsume(*memory, kG, 0xF0000000, 0xF0000000, 0) == RingConsumeRefusal::None);
    memory->ReadOnly(kG + kWorkerPending);
    UNSCOPED_INFO("submit plan: unwritable N");
    CHECK(PlanSubmitConsume(*memory, kG, token, kList, 0) == RingConsumeRefusal::PendingUnwritable);
    auto locked = makeConsumeDevice();
    locked->Write32(kList + 8, kList + 0x40);
    UNSCOPED_INFO("submit plan: nonzero entry N checks lock, token and list");
    CHECK(PlanSubmitConsume(*locked, kG, token, kList, 5) == RingConsumeRefusal::None);
    locked->ReadOnly(kG + kSubmitLock);
    UNSCOPED_INFO("submit plan: unwritable lock");
    CHECK(PlanSubmitConsume(*locked, kG, token, kList, 5) == RingConsumeRefusal::LockStorage);
    auto wrap = makeConsumeDevice();
    wrap->Write32(kList + 8, kList + 0x40);
    UNSCOPED_INFO("submit plan: a token buffer that wraps the address space");
    CHECK(PlanSubmitConsume(*wrap, kG, 0xFFFFFFF4, kList, 5) == RingConsumeRefusal::TokenWrap);
    for (const std::uint32_t offset : { 4U, 8U, 0xCU })
    {
        auto word = makeConsumeDevice();
        word->Write32(kList + 8, kList + 0x40);
        word->ReadOnly(token + offset);
        UNSCOPED_INFO("submit plan: each token word must be writable");
        CHECK(PlanSubmitConsume(*word, kG, token, kList, 5) == RingConsumeRefusal::TokenStorage);
    }
    for (const std::uint32_t word : { kList + 4, kList + 8, token, kList + 0x40 })
    {
        auto link = makeConsumeDevice();
        link->Write32(kList + 8, kList + 0x40);
        link->ReadOnly(word);
        UNSCOPED_INFO("submit plan: B550's four stores must be writable");
        CHECK(PlanSubmitConsume(*link, kG, token, kList, 5) == RingConsumeRefusal::ListLink);
    }
    auto tail = makeConsumeDevice();
    tail->Hole(kList + 8);
    UNSCOPED_INFO("submit plan: an unreadable list tail");
    CHECK(PlanSubmitConsume(*tail, kG, token, kList, 5) == RingConsumeRefusal::ListLink);
}

void pendingAndTokenStores()
{
    auto memory = makeConsumeDevice();
    memory->Write32(kG + kWorkerPending, 9);
    memory->log.clear();
    UNSCOPED_INFO("pending: an add of zero still stores");
    CHECK((StorePendingAdd(*memory, kG, 0) == std::optional<std::uint32_t>(9) && memory->log == std::vector<Write>{ { kG + kWorkerPending, 9 } }));
    memory->log.clear();
    UNSCOPED_INFO("pending: the add wraps at 32 bits");
    CHECK((StorePendingAdd(*memory, kG, 0xFFFFFFFF) == std::optional<std::uint32_t>(8) && memory->log == std::vector<Write>{ { kG + kWorkerPending, 8 } }));
    memory->Hole(kG + kWorkerPending);
    memory->log.clear();
    UNSCOPED_INFO("pending: an unreadable N stores nothing");
    CHECK((!StorePendingAdd(*memory, kG, 1) && memory->log.empty()));
    auto token = makeConsumeDevice();
    token->log.clear();
    UNSCOPED_INFO("token: stores succeed");
    CHECK(StoreDeferredToken(*token, kRing + 0x200, 0x30100, 0x7E000005));
    UNSCOPED_INFO("token: P+4 unmasked, P+8 the address, P+0xC the terminator, in order");
    CHECK(token->log == std::vector<Write>{ { kRing + 0x204, 0xFF000005 }, { kRing + 0x208, 0x30100 }, { kRing + 0x20C, 0xC0000000 } });
}

void cpuFenceModeAndFencePredicate()
{
    auto memory = makeConsumeDevice();
    UNSCOPED_INFO("cpu fence: off by default");
    CHECK(!FenceRunsInCpuMode(*memory, kG));
    memory->Write8(kG + kModeHigh, kModeCpuFence);
    UNSCOPED_INFO("cpu fence: bit 0x02 without a sink");
    CHECK(FenceRunsInCpuMode(*memory, kG));
    memory->Write32(kG + kCpuFenceSink, 0x82600110);
    UNSCOPED_INFO("cpu fence: a sink keeps the fence off the CPU path");
    CHECK(!FenceRunsInCpuMode(*memory, kG));
    memory->Hole(kG + kCpuFenceSink);
    UNSCOPED_INFO("cpu fence: unreadable fields are not CPU mode");
    CHECK(!FenceRunsInCpuMode(*memory, kG));
    // (next - requested) >= (next - completed), measured back from F.
    UNSCOPED_INFO("fence predicate: ordinary order");
    CHECK((RingFenceSatisfied(0x13, 0x11, 0x11) && RingFenceSatisfied(0x13, 0x11, 0x13) && !RingFenceSatisfied(0x13, 0x13, 0x11)));
    UNSCOPED_INFO("fence predicate: survives wrap");
    CHECK((RingFenceSatisfied(0x3, 0xFFFFFFFF, 0xFFFFFFFF) && !RingFenceSatisfied(0x3, 0xFFFFFFFF, 0xFFFFFFF9) && RingFenceSatisfied(0x3, 0xFFFFFFFF, 0x1)));
}

// BeginTiling's refusals and stores, against the generated body's order.
void beginTilingConsume()
{
    constexpr std::uint32_t kD280  = 0x8269D280;
    auto                    memory = makeConsumeDevice();
    const auto              put    = [&](std::uint32_t address, std::uint32_t value)
    {
        CHECK(memory->Write32(address, value));
    };
    UNSCOPED_INFO("begin: native_tiling_begin_consume is on by default");
    CHECK(TilingBeginConsumeCvar());

    put(kG + kTileRectCount, 1);
    UNSCOPED_INFO("begin: the native caller with one rectangle is admitted");
    CHECK(BeginTilingRefusal(*memory, kG, kD280).empty());
    UNSCOPED_INFO("begin: the other call site is refused");
    CHECK(!BeginTilingRefusal(*memory, kG, 0x8269D804).empty());
    put(kG + kTileRectCount, 0);
    UNSCOPED_INFO("begin: no rectangles is refused");
    CHECK(!BeginTilingRefusal(*memory, kG, kD280).empty());
    put(kG + kTileRectCount, kBeginRecordCapacity);
    UNSCOPED_INFO("begin: a full record is admitted");
    CHECK(BeginTilingRefusal(*memory, kG, kD280).empty());
    put(kG + kTileRectCount, kBeginRecordCapacity + 1);
    UNSCOPED_INFO("begin: rectangles past the record are refused");
    CHECK(!BeginTilingRefusal(*memory, kG, kD280).empty());
    auto hole = makeConsumeDevice();
    hole->Hole(kG + kTileRectCount);
    UNSCOPED_INFO("begin: an unreadable count is refused");
    CHECK(!BeginTilingRefusal(*hole, kG, kD280).empty());

    put(kG + kFenceLowCopy, 0xFFFFFFFF);
    put(kG + kFenceCursorCopy, 0x1234);
    for (std::uint32_t i = 0; i < 5; ++i)
        put(kG + kTileList + 4 * i, 0xA0 + i);
    memory->log.clear();
    UNSCOPED_INFO("begin: the state stores succeed");
    CHECK(StoreBeginTilingState(*memory, kG));
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> state{ { kG + kTilingNext, 0 },
                                                                      { kG + kTiling, 0x1234 },
                                                                      { kG + kPreviousList, 0xA0 },
                                                                      { kG + kPreviousList + 4, 0xA1 },
                                                                      { kG + kPreviousList + 8, 0xA2 },
                                                                      { kG + kPreviousList + 12, 0xA3 },
                                                                      { kG + kPreviousList + 16, 0xA4 } };
    UNSCOPED_INFO("begin: the flag wraps, then the tiling word, then the five words in order");
    CHECK(memory->log == state);

    put(kG + kTileRectCount, 2);
    put(kG + kTileFlags, 0x55);
    put(kG + kTileOriginX, 3);
    put(kG + kTileOriginY, 7);
    for (std::uint32_t i = 0; i < 8; ++i)
        put(kG + kTileRects + 4 * i, 100 + i);
    // The suffix is the previous record's bytes: the store leaves it.
    put(kList + kBeginRecordRects + 32, 0xBEEF);
    memory->log.clear();
    UNSCOPED_INFO("begin: the record stores succeed");
    CHECK(StoreBeginTilingRecord(*memory, kG, kList));
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> record{
        { kList, 0x80000000 },
        { kList + 4, 0x55 },
        { kList + 8, 2 },
        { kList + 12, 97 },
        { kList + 16, 94 },
        { kList + 20, 99 },
        { kList + 24, 96 },
        { kList + 28, 101 },
        { kList + 32, 98 },
        { kList + 36, 103 },
        { kList + 40, 100 },
        { kG + kListEnd, kList + 252 },
    };
    UNSCOPED_INFO("begin: head, rebased rectangles, then the cursor");
    CHECK(memory->log == record);
    UNSCOPED_INFO("begin: the suffix is untouched");
    CHECK(memory->Read32(kList + kBeginRecordRects + 32) == 0xBEEF);

    put(kG + kTileOriginY, 200);
    memory->log.clear();
    UNSCOPED_INFO("begin: a rebased word wraps as a 32-bit subtract");
    CHECK((StoreBeginTilingRecord(*memory, kG, kList) && memory->Read32(kList + 16) == 101U - 200U));

    put(kG + kTileRectCount, 0);
    memory->log.clear();
    UNSCOPED_INFO("begin: a count of zero writes only the head and cursor");
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> empty{ { kList, 0x80000000 }, { kList + 4, 0x55 }, { kList + 8, 0 }, { kG + kListEnd, kList + 252 } };
    CHECK((StoreBeginTilingRecord(*memory, kG, kList) && memory->log == empty));

    auto stop = makeConsumeDevice();
    stop->Hole(kList + 8);
    UNSCOPED_INFO("begin: a failed head store stops before the cursor");
    CHECK((!StoreBeginTilingRecord(*stop, kG, kList) && stop->Read32(kG + kListEnd) == 0));
}

// The token handler 0x826AB740 walk against lists laid out as the replay worker reads them.
// Expected stores and calls come from the handler's decoded instructions, in their order.
struct TokenEffects final : IWorkerTokenEffects
{
    using Event = std::pair<std::string, std::size_t>; // the effect and the stores made before it

    explicit TokenEffects(FakeMemory& storage)
    : memory(storage)
    {
    }

    void note(const std::string& text)
    {
        events.emplace_back(text, memory.log.size());
    }

    void Dispatch(std::uint32_t word) override
    {
        note(std::format("dispatch {:08X}", word));
    }

    void Link(std::uint32_t word) override
    {
        note(std::format("link {:08X}", word));
    }

    bool Reachable(WorkerCallee callee) override
    {
        return std::find(unreachable.begin(), unreachable.end(), callee) == unreachable.end();
    }

    std::uint32_t Unreachable() const override
    {
        return 0x7A000000;
    }

    bool Submit(const WorkerLive& registers, std::uint32_t dwords, std::uint32_t physical) override
    {
        record(registers);
        note(std::format("submit {:X} {:08X}", dwords, physical));
        return !failSubmit;
    }

    bool CopyRecord(const WorkerLive& registers, std::uint64_t destination, std::uint64_t source, std::uint32_t bytes) override
    {
        record(registers);
        sources.push_back(source);
        note(std::format("copy {:08X} {:08X} {}", static_cast<std::uint32_t>(destination), static_cast<std::uint32_t>(source), bytes));
        // The copy helper itself: the destination holds the source words.
        for (std::uint32_t offset = 0; realCopy && offset < bytes; offset += 4)
        {
            const auto word = memory.Read32(static_cast<std::uint32_t>(source) + offset);
            if (!word || !memory.Write32(static_cast<std::uint32_t>(destination) + offset, *word))
                return false;
        }
        return true;
    }

    bool Refresh(const WorkerLive& registers) override
    {
        record(registers);
        note("refresh");
        return true;
    }

    // 0x826AB058 and 0x826AB160 as the guest code has them: each range head's 16-byte entries
    // store 0x80000000 to the entry's pointer + 8, a head's last word is the next head or
    // 0xC0000000, and the second list is a list of heads. Bounded so a bad list cannot hang the test.
    bool RangeHead(std::uint32_t head)
    {
        for (std::uint32_t guard = 0; guard < 64; ++guard)
        {
            const auto end = memory.Read32(head);
            if (!end)
                return false;
            std::uint32_t cursor = head + 4;
            for (; cursor < *end; cursor += 16)
            {
                const auto pointer = memory.Read32(cursor);
                if (!pointer || !memory.Write32(*pointer + 8, 0x80000000U))
                    return false;
            }
            const auto next = memory.Read32(cursor);
            if (!next)
                return false;
            if (*next == 0xC0000000U)
                return true;
            head = *next;
        }
        return false;
    }

    bool RangeCall(std::uint32_t first, std::uint32_t second)
    {
        if (!RangeHead(first))
            return false;
        std::uint32_t list = second;
        for (std::uint32_t guard = 0; guard < 64; ++guard)
        {
            const auto end = memory.Read32(list);
            if (!end)
                return false;
            std::uint32_t at = list + 4;
            for (; at < *end; at += 4)
            {
                const auto head = memory.Read32(at);
                if (!head || !RangeHead(*head))
                    return false;
            }
            const auto next = memory.Read32(at);
            if (!next)
                return false;
            if (*next == 0xC0000000U)
                return true;
            list = *next;
        }
        return false;
    }

    bool NoteRange(const WorkerLive& registers, std::uint64_t destination, std::uint32_t first, std::uint32_t second) override
    {
        record(registers);
        note(std::format("range {:08X} {:X} {:X}", static_cast<std::uint32_t>(destination), first, second));
        return !modelRange || RangeCall(first, second);
    }

    bool modelRange = false;

    FakeMemory&                memory;
    std::vector<Event>         events;
    bool                       failSubmit = false;
    bool                       realCopy   = false;
    std::vector<WorkerLive>    lives;   // the registers at each call
    std::vector<std::uint64_t> sources; // r4 of each record copy

    void record(const WorkerLive& registers)
    {
        live.push_back(registers.r31);
        lives.push_back(registers);
    }

    std::vector<WorkerCallee>  unreachable;
    std::vector<std::uint64_t> live; // r31 at each call
};

// The view table: each entry of the SDK's map_info, and the aliases between entries.
void guestViewKeys()
{
    const auto key = [](std::uint32_t address, std::uint64_t bytes = 1)
    {
        return GuestSpanKey(address, bytes);
    };
    // Entries with overlapping backing give equal keys for the same bytes.
    for (std::size_t i = 0; i < kGuestViews.size(); ++i)
    {
        for (std::size_t j = i + 1; j < kGuestViews.size(); ++j)
        {
            const auto& a    = kGuestViews[i];
            const auto& b    = kGuestViews[j];
            const auto  aEnd = a.backing + (a.last - a.first), bEnd = b.backing + (b.last - b.first);
            const auto  from = std::max(a.backing, b.backing);
            if (from > aEnd || from > bEnd)
                continue;
            const auto addressA = a.first + (from - a.backing), addressB = b.first + (from - b.backing);
            UNSCOPED_INFO(std::format("entries {} and {} name the same backing at {:X}", i, j, from));
            if (addressA <= 0xFFFFFFFFULL && addressB <= 0xFFFFFFFFULL)
                CHECK((key(static_cast<std::uint32_t>(addressA)) == key(static_cast<std::uint32_t>(addressB))));
            else
                CHECK((a.backing == b.backing || addressA > 0xFFFFFFFFULL || addressB > 0xFFFFFFFFULL));
        }
    }
    for (const std::uint32_t x : { 0U, 0x1234U, 0xFFFFFCU })
    {
        UNSCOPED_INFO(std::format("0x80000000 and 0x90000000 name the same bytes at +{:X}", x));
        CHECK((key(0x80000000 + x) && key(0x80000000 + x) == key(0x90000000 + x)));
        CHECK((key(0xA0000000 + x) && key(0xA0000000 + x) == key(0xC0000000 + x) && key(0xA0000000 + x) == key(0x7F000000 + x)));
    }
    for (const std::uint32_t x : { 0U, 0x1234U, 0x1FFFE000U })
    {
        UNSCOPED_INFO(std::format("0xE0000000 + {:X} is 0xC0000000 + that + 0x1000", x));
        CHECK((key(0xE0000000 + x) && key(0xE0000000 + x) == key(0xC0000000 + x + 0x1000)));
    }
    CHECK(!key(0xFFFFF000));
    CHECK(key(0xFFFFEFFC, 4).has_value());
    CHECK(!key(0xFFFFEFFC, 8));
    CHECK(!key(0x8FFFFFFC, 8)); // a span across a view boundary has no key
    CHECK(!key(0x3FFFFFFC, 8));
    CHECK(!key(0x80000000, 0));
}

void workerTokenWalk()
{
    namespace wl                  = worker_layout;
    constexpr std::uint32_t kW    = 0x40030000;
    constexpr std::uint32_t kList = 0xC0001000;
    constexpr std::uint32_t kEnd  = 0xC0000000;
    using Events                  = std::vector<TokenEffects::Event>;
    using Stores                  = std::vector<Write>;
    const auto at                 = [&](std::uint32_t index)
    {
        return kList + 4 * index;
    };
    // A worker whose empty list holds the terminator, and a list area.
    const auto fresh = [&]
    {
        auto memory = std::make_unique<FakeMemory>();
        memory->Map(kW, 0x400);
        memory->Map(kList, 0x400);
        memory->Write32(kW + wl::kEmptyList, kEnd);
        return memory;
    };
    // Two empty range lists for a 0x89 at `first` and `second`: a head with no entries followed
    // by the terminator, and one tile in the worker's record.
    const auto rangeLists = [&](FakeMemory& memory, std::uint32_t first, std::uint32_t second)
    {
        memory.Write32(at(first), at(first + 1));
        memory.Write32(at(first + 1), kEnd);
        memory.Write32(at(second), at(second + 1));
        memory.Write32(at(second + 1), kEnd);
        memory.Write32(kW + wl::kTileCount, 1);
    };
    const auto walk = [&](FakeMemory& memory, TokenEffects& effects, std::uint32_t cursor)
    {
        memory.log.clear();
        return WalkWorkerTokens(memory, effects, kW, cursor);
    };

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x00010004);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a first word with bit 31 clear returns the cursor with nothing dispatched");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x80000000);
        for (std::uint32_t i = 1; i <= 62; ++i)
            memory->Write32(at(i), 0x5000 + i);
        memory->Write32(at(63), kEnd);
        memory->Write32(kW + wl::kTile, 7);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("0x80: the record copy comes first, then W34, the cursor moves 0xFC and W164 and W168 are stored");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(63)));
        CHECK((effects.events == Events{ { "dispatch 80000000", 0 }, { std::format("copy {:08X} {:08X} 248", kW + wl::kRecord, at(1)), 0 }, { "dispatch C0000000", 3 } }));
        CHECK((memory->log == Stores{ { kW + wl::kTile, 0 }, { kW + wl::kMask, 0x7FFFFFFF }, { kW + wl::kSelected, 0xFFFFFFFF } }));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x81ABCDEF);
        memory->Write32(at(1), 0x1ABC0000);
        memory->Write32(at(2), kEnd);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("0x81: the 24-bit dword count and the physical word go to the publisher; the cursor moves 8");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(2)));
        CHECK((effects.events == Events{ { "dispatch 81ABCDEF", 0 }, { "submit ABCDEF 1ABC0000", 0 }, { "dispatch C0000000", 0 } }));
        CHECK(memory->log.empty());
    }

    // 0x83: W164... stores W16C then W30; W30 gains bit 31 only with a tile past zero and bit 1 of W6C.
    for (const auto [tile, record, expectBit31] : std::vector<std::tuple<std::uint32_t, std::uint32_t, bool>>{ { 0, 2, false }, { 2, 1, false }, { 2, 2, true } })
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x83000000);
        memory->Write32(at(1), kEnd);
        memory->Write32(kW + wl::kFlags, 5);
        memory->Write32(kW + wl::kTile, tile);
        memory->Write32(kW + wl::kRecord, record);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        Stores       stores{ { kW + wl::kSavedBegin, at(0) }, { kW + wl::kFlags, 0x40000005 } };
        if (expectBit31)
            stores.emplace_back(kW + wl::kFlags, 0xC0000005);
        UNSCOPED_INFO(std::format("0x83 with W34 {} and W6C {}: W16C, W30 and the refresh in order", tile, record));
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(1)));
        CHECK(memory->log == stores);
        CHECK((effects.events == Events{ { "dispatch 83000000", 0 }, { "refresh", stores.size() }, { "dispatch C0000000", stores.size() } }));
    }

    // 0x84 clears bit 30; bit 31 set resumes at W170 without a refresh.
    for (const bool resume : { false, true })
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x84000000);
        memory->Write32(at(1), kEnd);
        memory->Write32(at(5), kEnd);
        memory->Write32(kW + wl::kFlags, resume ? 0xC0000001 : 0x40000001);
        memory->Write32(kW + wl::kSavedEnd, at(5));
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO((resume ? "0x84 with bit 31 set: W30 loses bit 30 and the cursor is W170" : "0x84 with bit 31 clear: W30 loses bit 30, then the refresh"));
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == (resume ? at(5) : at(1))));
        CHECK((memory->log == Stores{ { kW + wl::kFlags, resume ? 0x80000001U : 0x00000001U } }));
        CHECK((effects.events == (resume ? Events{ { "dispatch 84000000", 0 }, { "dispatch C0000000", 1 } } : Events{ { "dispatch 84000000", 0 }, { "refresh", 1 }, { "dispatch C0000000", 1 } })));
    }

    // 0x85 stores W170, toggles bit 31 and resumes at W16C when it ends set.
    for (const bool resume : { false, true })
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x85000000);
        memory->Write32(at(1), kEnd);
        memory->Write32(at(5), kEnd);
        memory->Write32(kW + wl::kFlags, resume ? 0x00000003 : 0x80000003);
        memory->Write32(kW + wl::kSavedBegin, at(5));
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO((resume ? "0x85 with bit 31 clear: W170 is the cursor, bit 31 is set and the cursor is W16C" : "0x85 with bit 31 set: W170 is the cursor, bit 31 is cleared, then the refresh"));
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == (resume ? at(5) : at(1))));
        CHECK((memory->log == Stores{ { kW + wl::kSavedEnd, at(0) }, { kW + wl::kFlags, resume ? 0x80000003U : 0x00000003U } }));
        CHECK((effects.events == (resume ? Events{ { "dispatch 85000000", 0 }, { "dispatch C0000000", 2 } } : Events{ { "dispatch 85000000", 0 }, { "refresh", 2 }, { "dispatch C0000000", 2 } })));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x86000000);
        memory->Write32(at(1), kEnd);
        memory->Write32(kW + wl::kFlags, 1);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("0x86: W174 is its own address, W30 gains bit 29, then the refresh");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(1)));
        CHECK((memory->log == Stores{ { kW + wl::kSavedLoop, at(0) }, { kW + wl::kFlags, 0x20000001 } }));
        CHECK((effects.events == Events{ { "dispatch 86000000", 0 }, { "refresh", 2 }, { "dispatch C0000000", 2 } }));
    }

    // 0x87 counts the tile and loops back to W174 until the count is reached.
    for (const bool loop : { true, false })
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x87000000);
        memory->Write32(at(1), kEnd);
        memory->Write32(at(5), kEnd);
        memory->Write32(kW + wl::kTile, loop ? 0 : 1);
        memory->Write32(kW + wl::kTileCount, 2);
        memory->Write32(kW + wl::kFlags, 0x20000001);
        memory->Write32(kW + wl::kSavedLoop, at(5));
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO((loop ? "0x87 below the tile count: W34 and W30 are stored and the cursor is W174" : "0x87 at the tile count: W34 and W30 are stored, then the refresh"));
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == (loop ? at(5) : at(1))));
        CHECK((memory->log == Stores{ { kW + wl::kTile, loop ? 1U : 2U }, { kW + wl::kFlags, 0x00000001 } }));
        CHECK((effects.events == (loop ? Events{ { "dispatch 87000000", 0 }, { "dispatch C0000000", 2 } } : Events{ { "dispatch 87000000", 0 }, { "refresh", 2 }, { "dispatch C0000000", 2 } })));
    }

    // 0x88 jumps to the worker's empty list when the mask meets the selector.
    for (const bool hit : { true, false })
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x88000000);
        memory->Write32(at(1), hit ? 0x04 : 0x10);
        memory->Write32(at(2), kEnd);
        memory->Write32(kW + wl::kMask, 0x0F);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO((hit ? "0x88 with a selector in the mask: W48 is the next cursor and the walk continues at W+0x54" : "0x88 outside the mask advances 8"));
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == (hit ? kW + wl::kEmptyList : at(2))));
        CHECK((memory->log == (hit ? Stores{ { kW + wl::kAlternate, at(2) } } : Stores{})));
    }

    // 0x89 notes the ranges only while bit 31 of W164 is set.
    for (const bool note : { true, false })
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x89000000);
        memory->Write32(at(1), kList + 0x40);
        memory->Write32(at(2), kList + 0x80);
        memory->Write32(at(3), kEnd);
        rangeLists(*memory, 16, 32);
        memory->Write32(kW + wl::kMask, note ? 0x80000000 : 0x7FFFFFFF);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO((note ? "0x89 with bit 31 of W164 set: the range call, then the cursor moves 12" : "0x89 with bit 31 of W164 clear: no call, the cursor moves 12"));
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(3) && memory->log.empty()));
        CHECK((effects.events == (note ? Events{ { "dispatch 89000000", 0 }, { std::format("range {:08X} {:X} {:X}", kW + wl::kRecord, kList + 0x40, kList + 0x80), 0 }, { "dispatch C0000000", 0 } }
                                       : Events{ { "dispatch 89000000", 0 }, { "dispatch C0000000", 0 } })));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0xC00010FC);
        memory->Write32(at(64), kEnd);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a word with both high bits set is a link: the cursor is the word plus 4");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(64)));
        CHECK((effects.events == Events{ { "dispatch C00010FC", 0 }, { "link C00010FC", 0 }, { "dispatch C0000000", 0 } }));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x8F000000);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a 0x8F word is followed as a link too; the unreadable target hands the list to Original there");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && result.cursor == 0x8F000004));
        CHECK((effects.events == Events{ { "dispatch 8F000000", 0 }, { "link 8F000000", 0 } }));
    }

    // A recorded two-tile replay: record, loop start, one command buffer, loop end.
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x80000000);
        for (std::uint32_t i = 1; i <= 62; ++i)
            memory->Write32(at(i), 0x5000 + i);
        memory->Write32(at(63), 0x86000000);
        memory->Write32(at(64), 0x81000010);
        memory->Write32(at(65), 0x2000);
        memory->Write32(at(66), 0x87000000);
        memory->Write32(at(67), kEnd);
        memory->Write32(at(2), 2); // the tile count: the copy puts payload word 1 at W70
        TokenEffects effects(*memory);
        effects.realCopy  = true;
        const auto result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a two-tile replay loops through 0x86 and 0x87 twice and ends at the terminator");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(67)));
        std::vector<std::string> names;
        for (const auto& event : effects.events)
            names.push_back(event.first.substr(0, event.first.find(' ')));
        CHECK((names == std::vector<std::string>{ "dispatch", "copy", "dispatch", "refresh", "dispatch", "submit", "dispatch", "dispatch", "refresh", "dispatch", "submit", "dispatch", "refresh", "dispatch" }));
        CHECK((memory->Word(kW + wl::kTile) == 2 && memory->Word(kW + wl::kFlags) == 0 && memory->Word(kW + wl::kSavedLoop) == at(63) && memory->Word(kW + wl::kMask) == 0x7FFFFFFF));
        UNSCOPED_INFO("the copy put the payload in the worker: W6C is word 0, W70 the tile count");
        CHECK((memory->Word(kW + wl::kRecord) == 0x5001 && memory->Word(kW + wl::kTileCount) == 2));
        UNSCOPED_INFO("each call sees r31 as the handler has it: the cursor before a record or a submit, after the add for a refresh");
        CHECK((effects.live == std::vector<std::uint64_t>{ at(0), at(64), at(64), at(64), at(64), at(67) }));
    }

    // r9 to r11 at each call, as the guest's dispatch chain and token body leave them.
    {
        const auto one = [&](std::initializer_list<std::uint32_t> words, const auto& setup)
        {
            auto          memory = fresh();
            std::uint32_t index  = 0;
            for (const auto word : words)
                memory->Write32(at(index++), word);
            memory->Write32(at(index), kEnd);
            rangeLists(*memory, 16, 32);
            setup(*memory);
            TokenEffects effects(*memory);
            const auto   result = walk(*memory, effects, at(0));
            return std::make_pair(result, effects.lives);
        };
        const auto none = [](FakeMemory&)
        {
        };
        using Lives   = std::vector<WorkerLive>;
        const auto eq = [](const Lives& got, const Lives& want)
        {
            if (got.size() != want.size())
                return false;
            for (std::size_t i = 0; i < got.size(); ++i)
                if (got[i].r9 != want[i].r9 || got[i].r10 != want[i].r10 || got[i].r11 != want[i].r11)
                    return false;
            return true;
        };
        // 0x80: r9 is the sign-extended compare value, r10 the word, r11 the word's high byte.
        auto copy = one({ 0x80000000U }, none);
        UNSCOPED_INFO("0x80: r9 0xFFFFFFFF80000000, r10 the word, r11 the high byte");
        CHECK((eq(copy.second, { { 0, 0xFFFFFFFF80000000ULL, 0x80000000ULL, 0x80000000ULL } })));
        auto submit = one({ 0x81ABCDEFU, 0x1ABC0000U }, none);
        UNSCOPED_INFO("0x81: r9 0xFFFFFFFF81000000, r10 the 24-bit count, r11 the payload");
        CHECK((eq(submit.second, { { 0, 0xFFFFFFFF81000000ULL, 0xABCDEFULL, 0x1ABC0000ULL } })));
        auto begin = one({ 0x83000000U }, [&](FakeMemory& m)
                         {
                             m.Write32(kW + wl::kFlags, 5);
                             m.Write32(kW + wl::kTile, 0);
                         });
        UNSCOPED_INFO("0x83 at tile zero: r10 is the tile, r11 the flags with bit 30");
        CHECK((eq(begin.second, { { 0, 0xFFFFFFFF83000000ULL, 0, 0x40000005ULL } })));
        auto second = one({ 0x83000000U }, [&](FakeMemory& m)
                          {
                              m.Write32(kW + wl::kFlags, 5);
                              m.Write32(kW + wl::kTile, 2);
                              m.Write32(kW + wl::kRecord, 2);
                          });
        UNSCOPED_INFO("0x83 past tile zero with bit 1 of W6C: r10 is that bit, r11 gains bit 31");
        CHECK((eq(second.second, { { 0, 0xFFFFFFFF83000000ULL, 2, 0xC0000005ULL } })));
        auto resume = one({ 0x84000000U }, [&](FakeMemory& m)
                          {
                              m.Write32(kW + wl::kFlags, 0x40000005);
                          });
        UNSCOPED_INFO("0x84 refresh: r10 is the cleared bit 31, r11 the old flags over the new");
        CHECK((eq(resume.second, { { 0, 0xFFFFFFFF84000000ULL, 0, 0x4000000500000005ULL } })));
        auto toggle = one({ 0x85000000U }, [&](FakeMemory& m)
                          {
                              m.Write32(kW + wl::kFlags, 0x80000005);
                          });
        UNSCOPED_INFO("0x85 refresh: r10 is the cleared bit 31, r11 the new flags");
        CHECK((eq(toggle.second, { { 0, 0xFFFFFFFF85000000ULL, 0, 5 } })));
        auto loop = one({ 0x86ABCDEFU }, none);
        UNSCOPED_INFO("0x86 refresh: r10 is the word, r11 the flags with bit 29");
        CHECK((eq(loop.second, { { 0, 0xFFFFFFFF86000000ULL, 0x86ABCDEFULL, 0x20000000ULL } })));
        auto end = one({ 0x87000000U }, [&](FakeMemory& m)
                       {
                           m.Write32(kW + wl::kFlags, 0x20000005);
                           m.Write32(kW + wl::kTile, 0);
                           m.Write32(kW + wl::kTileCount, 1);
                       });
        UNSCOPED_INFO("0x87 refresh: r9 the tile count, r10 the old flags over the new, r11 the tile plus one");
        CHECK((eq(end.second, { { 0, 1, 0x2000000500000005ULL, 1 } })));
        auto range = one({ 0x89ABCDEFU, 0, 0 }, [&](FakeMemory& m)
                         {
                             m.Write32(at(1), at(16));
                             m.Write32(at(2), at(32));
                             m.Write32(kW + wl::kMask, 0x80000000U);
                         });
        UNSCOPED_INFO("0x89 call: r9 0xFFFFFFFF89000000, r10 the word, r11 bit 31 of the mask");
        CHECK((eq(range.second, { { 0, 0xFFFFFFFF89000000ULL, 0x89ABCDEFULL, 0x80000000ULL } })));
    }

    // r3 and r4 of the record copy are 64-bit: r4 is the cursor plus 4 at full width.
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x80000000);
        memory->Write32(at(63), kEnd);
        TokenEffects effects(*memory);
        const auto   cursor = (std::uint64_t{ 0x12 } << 32) | at(0);
        const auto   result = WalkWorkerTokens(*memory, effects, kW, cursor);
        UNSCOPED_INFO("the record copy receives the 64-bit cursor plus 4");
        CHECK((result.end == WorkerWalkEnd::Returned && effects.sources == std::vector<std::uint64_t>{ cursor + 4 }));
    }

    // Tokens the host does not model end the walk before their first effect.
    for (const std::uint32_t word : { 0x82000000U, 0x8A000000U, 0x8B000000U, 0x8C000000U, 0x8C000001U, 0x8D000000U, 0x8E000010U })
    {
        const auto expected = static_cast<WorkerRefusal>(static_cast<std::uint32_t>(WorkerRefusal::Token82) + ((word >> 24) == 0x82 ? 0 : (word >> 24) - 0x89));
        auto       memory   = fresh();
        memory->Write32(at(0), 0x81000004);
        memory->Write32(at(1), 0x2000);
        memory->Write32(at(2), word);
        memory->Write32(at(3), kEnd);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO(std::format("{:08X} is refused at its own word after the 0x81 before it ran", word));
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == expected && result.cursor == at(2)));
        CHECK((effects.events == Events{ { "dispatch 81000004", 0 }, { "submit 4 00002000", 0 } }));
        CHECK(memory->log.empty());

        auto first = fresh();
        first->Write32(at(0), word);
        TokenEffects none(*first);
        const auto   immediate = walk(*first, none, at(0));
        UNSCOPED_INFO(std::format("{:08X} as the first word is refused with the cursor unchanged", word));
        CHECK((immediate.end == WorkerWalkEnd::Refused && immediate.cursor == at(0) && none.events.empty() && first->log.empty()));
    }

    {
        auto         memory = fresh();
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, 0x10);
        UNSCOPED_INFO("an unreadable cursor is refused as it is");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && result.cursor == 0x10 && effects.events.empty()));
    }

    {
        auto memory = fresh();
        memory->Write32(at(255), 0x81000004);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(255));
        UNSCOPED_INFO("a 0x81 whose physical word is past the mapping is refused before it dispatches");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && result.cursor == at(255) && effects.events.empty()));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x84000000);
        memory->Hole(kW + wl::kFlags);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a token whose worker field is unreadable is refused before it dispatches");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x86000000);
        memory->ReadOnly(kW + wl::kSavedLoop);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a token whose worker field is read-only is refused before it stores anything");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && effects.events.empty() && memory->log.empty()));
    }

    {
        auto memory = fresh();
        memory->Write32(at(0), 0x81000004);
        memory->Write32(at(1), 0x2000);
        TokenEffects effects(*memory);
        effects.failSubmit = true;
        const auto result  = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a call that fails after the token began is a fault at that token");
        CHECK((result.end == WorkerWalkEnd::Faulted && result.cursor == at(0)));
    }

    // A callee whose stack or argument stores are not reachable refuses its token whole.
    for (const auto& [word, callee, mask] : std::vector<std::tuple<std::uint32_t, WorkerCallee, std::uint32_t>>{ { 0x80000000U, WorkerCallee::Copy, 0 },
                                                                                                                 { 0x81000004U, WorkerCallee::Submit, 0 },
                                                                                                                 { 0x83000000U, WorkerCallee::Refresh, 0 },
                                                                                                                 { 0x84000000U, WorkerCallee::Refresh, 0 },
                                                                                                                 { 0x85000000U, WorkerCallee::Refresh, 0 },
                                                                                                                 { 0x86000000U, WorkerCallee::Refresh, 0 },
                                                                                                                 { 0x87000000U, WorkerCallee::Refresh, 0 },
                                                                                                                 { 0x89000000U, WorkerCallee::Range, 0x80000000U } })
    {
        auto memory = fresh();
        memory->Write32(at(0), word);
        for (std::uint32_t i = 1; i <= 62; ++i)
            memory->Write32(at(i), 0x5000 + i);
        memory->Write32(at(1), at(8)); // readable range lists for 0x89
        memory->Write32(at(2), at(12));
        rangeLists(*memory, 8, 12);
        memory->Write32(kW + wl::kMask, mask);
        TokenEffects effects(*memory);
        effects.unreachable.push_back(callee);
        const auto result = walk(*memory, effects, at(0));
        UNSCOPED_INFO(std::format("{:08X} is refused before its first store when its callee's stack is not reachable", word));
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
        CHECK(result.address == 0x7A000000); // the refusal names the stack address the callee could not reach
    }

    // 0x89's range pointers are loaded by the callee at once: an unreadable head is refused.
    // and so is a head whose next word lies past the mapping (the callee loads it unconditionally).
    for (const auto& [first, second] : std::vector<std::pair<std::uint32_t, std::uint32_t>>{ { 0, at(32) }, { at(16), 0 }, { kList + 0x3FC, at(32) }, { at(16), kList + 0x3FC } })
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x89000000);
        memory->Write32(at(1), first);
        memory->Write32(at(2), second);
        memory->Write32(at(3), kEnd);
        rangeLists(*memory, 16, 32);
        memory->Write32(kList + 0x3FC, kList + 0x3FC); // a head with no entries, its next word unmapped
        memory->Write32(kW + wl::kMask, 0x80000000U);
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("0x89 with a null range pointer, or a head whose next word is unreadable, is refused before it dispatches");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
    }

    // A range call with entries. The first head holds one entry and chains to a second head with
    // another; the second list is one head with an entry. Each entry stores through its pointer + 8,
    // so the pointers below decide where 0x826AB160's three stores land: `p1` and `p2` in the
    // first list (the second reached by its chain), `p3` in the second list.
    constexpr std::uint32_t kStackLow    = kList + 4 * 56;
    constexpr std::uint32_t kStackBytes  = 32;
    const auto              rangeEntries = [&](FakeMemory& memory, std::uint32_t p1, std::uint32_t p2, std::uint32_t p3)
    {
        memory.Write32(at(0), 0x89000000);
        memory.Write32(at(1), at(16));
        memory.Write32(at(2), at(32));
        memory.Write32(at(3), kEnd);
        memory.Write32(at(16), at(21)); // head: end word, one entry, then the chain to the next head
        memory.Write32(at(17), p1);
        memory.Write32(at(21), at(24));
        memory.Write32(at(24), at(29)); // the chained head: one entry, then the terminator
        memory.Write32(at(25), p2);
        memory.Write32(at(29), kEnd);
        memory.Write32(at(32), at(34)); // the second list: one head pointer, then the terminator
        memory.Write32(at(33), at(48));
        memory.Write32(at(34), kEnd);
        memory.Write32(at(48), at(53)); // that head: one entry
        memory.Write32(at(49), p3);
        memory.Write32(at(53), kEnd);
        memory.Write32(kW + wl::kTileCount, 1);
        memory.Write32(kW + wl::kMask, 0x80000000U);
    };
    const auto storeAddresses = [&](const FakeMemory& memory)
    {
        std::vector<std::uint32_t> addresses;
        for (const auto& [address, value] : memory.log)
            addresses.push_back(address);
        std::sort(addresses.begin(), addresses.end());
        return addresses;
    };
    const auto stackWalk = [&](FakeMemory& memory, TokenEffects& effects)
    {
        memory.log.clear();
        WorkerWalkOptions options;
        options.stackLow   = kStackLow;
        options.stackBytes = kStackBytes;
        return WalkWorkerTokens(memory, effects, kW, at(0), options);
    };

    {
        auto memory = fresh();
        rangeEntries(*memory, at(40) - 8, at(42) - 8, at(44) - 8);
        TokenEffects effects(*memory);
        effects.modelRange = true;
        const auto result  = stackWalk(*memory, effects);
        UNSCOPED_INFO("a range call with entries in the first head, its chained head and the second list runs: the model's stores are the three entry targets");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(3) && effects.events.size() == 3 && storeAddresses(*memory) == std::vector<std::uint32_t>{ at(40), at(42), at(44) }));
    }

    // Each entry's target is checked: one on the stack words, whichever list or chain reaches it,
    // is refused whole with nothing stored or dispatched; one a word short of the stack is not.
    for (const std::uint32_t index : { 0U, 1U, 2U })
    {
        for (const std::uint32_t target : { kStackLow, kStackLow + 4, kStackLow + 28, kStackLow - 3, kStackLow + 31 })
        {
            auto                         memory = fresh();
            std::array<std::uint32_t, 3> pointers{ at(40) - 8, at(42) - 8, at(44) - 8 };
            pointers[index] = target - 8;
            rangeEntries(*memory, pointers[0], pointers[1], pointers[2]);
            TokenEffects effects(*memory);
            effects.modelRange = true;
            const auto result  = stackWalk(*memory, effects);
            UNSCOPED_INFO(std::format("a range store aimed at {:08X} by entry {} (guest stack {:08X}) is refused whole", target, index, kStackLow));
            CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Stack && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
        }
        for (const std::uint32_t target : { kStackLow - 4, kStackLow + kStackBytes })
        {
            auto                         memory = fresh();
            std::array<std::uint32_t, 3> pointers{ at(40) - 8, at(42) - 8, at(44) - 8 };
            pointers[index] = target - 8;
            rangeEntries(*memory, pointers[0], pointers[1], pointers[2]);
            memory->Write32(at(57), 0); // the neighbours of the stack words are inside the mapping
            TokenEffects effects(*memory);
            effects.modelRange = true;
            const auto result  = stackWalk(*memory, effects);
            UNSCOPED_INFO(std::format("a range store aimed at {:08X}, clear of the stack words, runs", target));
            CHECK((result.end == WorkerWalkEnd::Returned && effects.events.size() == 3));
        }
    }

    // Without a stack region the same list runs: the check is the caller's to ask for.
    {
        auto memory = fresh();
        rangeEntries(*memory, kStackLow - 8, at(42) - 8, at(44) - 8);
        TokenEffects effects(*memory);
        effects.modelRange = true;
        memory->log.clear();
        const auto result = WalkWorkerTokens(*memory, effects, kW, at(0));
        UNSCOPED_INFO("with no stack region given, a range store to those words is not refused");
        CHECK((result.end == WorkerWalkEnd::Returned));
    }

    // A store onto a word the enumeration used to find the targets could redirect later ones:
    // refused, for any of the words and for a store that overlaps one in part.
    for (const std::uint32_t used : { at(16), at(17), at(21), at(24), at(25), at(29), at(32), at(33), at(34), at(48), at(49), at(53), at(33) + 2, at(21) - 1, at(1) })
    {
        auto memory = fresh();
        rangeEntries(*memory, used - 8, at(42) - 8, at(44) - 8);
        TokenEffects effects(*memory);
        effects.modelRange = true;
        const auto result  = stackWalk(*memory, effects);
        const bool listed  = used != at(1); // the token's own words are read by the host, not the helper
        UNSCOPED_INFO(std::format("a range store onto {:08X}, a word the list walk read, is refused whole", used));
        CHECK((listed ? (result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Alias && result.cursor == at(0) && effects.events.empty() && memory->log.empty())
                      : (result.end == WorkerWalkEnd::Returned)));
    }

    // Every guard compares the bytes, not the names a view gives them. The physical views share
    // memory: 0xA0000000 + x names the byte 0xC0000000 + x does, and 0xE0000000 + x the byte
    // 0xC0000000 + x + 0x1000 (the SDK's offset for that view). `kListA` and `kListE` are the A-
    // and E-view names of the list area at `kList`; the second worker `kW2` is in the C view.
    constexpr std::uint32_t kListA = 0xA0001000, kListE = 0xE0000000;
    constexpr std::uint32_t kW2 = 0xC0002000, kW2A = 0xA0002000, kW2E = 0xE0001000;
    const auto              aliased = [&]
    {
        auto memory = fresh();
        memory->Alias(kListA, kList, 0x400);
        memory->Alias(kListE, kList, 0x400);
        memory->Map(kW2, 0x400);
        memory->Alias(kW2A, kW2, 0x400);
        memory->Alias(kW2E, kW2, 0x400);
        memory->Write32(kW2 + wl::kTileCount, 1);
        memory->Write32(kW2 + wl::kMask, 0x80000000U);
        return memory;
    };
    const auto prescanned = [&](FakeMemory& memory, std::uint32_t w, std::uint32_t stackLow, std::uint32_t stackBytes, const WorkerRegions& regions = {})
    {
        std::vector<WorkerStep> steps;
        TokenEffects            reachable(memory);
        memory.log.clear();
        return PrescanWorkerTokens(memory, reachable, w, at(0), 1000, &steps, stackLow, stackBytes, regions);
    };

    // The stack named through one view, a range store through another (the E offset included).
    for (const bool stackViaE : { true, false })
    {
        auto                memory   = aliased();
        const std::uint32_t stackLow = stackViaE ? kListE + 4 * 56 : kList + 4 * 56;
        const std::uint32_t target   = stackViaE ? kList + 4 * 56 + 4 : kListE + 4 * 56 + 4;
        rangeEntries(*memory, target - 8, at(42) - 8, at(44) - 8);
        TokenEffects effects(*memory);
        effects.modelRange = true;
        memory->log.clear();
        WorkerWalkOptions options;
        options.stackLow   = stackLow;
        options.stackBytes = kStackBytes;
        const auto result  = WalkWorkerTokens(*memory, effects, kW, at(0), options);
        UNSCOPED_INFO(std::format("a range store at {:08X} on the stack {:08X} named through another view is refused whole", target, stackLow));
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Stack && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
        const auto scan = prescanned(*memory, kW, stackLow, kStackBytes);
        UNSCOPED_INFO("the prescan refuses the same store as Stack");
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Stack));
    }

    // A range store through the A view onto a word the walk used to find its targets.
    for (const std::uint32_t used : { at(16), at(21), at(25), at(33), at(34), at(49), at(53) })
    {
        auto memory = aliased();
        rangeEntries(*memory, kListA + (used - kList) - 8, at(42) - 8, at(44) - 8);
        TokenEffects effects(*memory);
        effects.modelRange = true;
        const auto result  = stackWalk(*memory, effects);
        UNSCOPED_INFO(std::format("a range store onto {:08X} named through the A view is refused whole", used));
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Alias && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
    }

    // A range store through the A or E view onto the worker words the walk reads and writes,
    // whose edges are W+0x30 and W+0x178.
    for (const auto& [view, offset, refused] : std::vector<std::tuple<std::uint32_t, std::uint32_t, bool>>{ { kW2A, wl::kFlags, true },
                                                                                                            { kW2A, wl::kSavedLoop, true },
                                                                                                            { kW2A, wl::kFlags - 3, true },
                                                                                                            { kW2E, wl::kMask, true },
                                                                                                            { kW2A, wl::kFlags - 4, false },
                                                                                                            { kW2A, wl::kSavedLoop + 4, false } })
    {
        auto memory = aliased();
        rangeEntries(*memory, view + offset - 8, at(42) - 8, at(44) - 8);
        memory->Write32(kW2 + wl::kTileCount, 1);
        memory->Write32(kW2 + wl::kMask, 0x80000000U);
        TokenEffects effects(*memory);
        effects.modelRange = true;
        memory->log.clear();
        const auto result = WalkWorkerTokens(*memory, effects, kW2, at(0), {});
        UNSCOPED_INFO(std::format("a range store at {:08X}+{:X} on the worker named through another view: refused={}", view, offset, refused));
        CHECK((refused ? (result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Alias && effects.events.empty() && memory->log.empty())
                       : (result.end == WorkerWalkEnd::Returned && effects.events.size() == 3)));
    }

    // 0x80: the destination (W+0x6C) overlapping the source list through another view is refused
    // by the walk and by the prescan, with nothing copied.
    {
        auto memory = aliased();
        memory->Write32(at(0), 0x80000000);
        const std::uint32_t worker = kListA + 0x20; // W+0x6C is the list's byte 0x8C, inside the source
        TokenEffects        effects(*memory);
        memory->log.clear();
        const auto result = WalkWorkerTokens(*memory, effects, worker, at(0), {});
        UNSCOPED_INFO("0x80 whose record destination overlaps its source through another view is refused whole");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Alias && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
        const auto scan = prescanned(*memory, worker, 0, 0);
        UNSCOPED_INFO("the prescan refuses the same copy as Alias");
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Alias && memory->log.empty()));
    }

    // A worker whose record (the 0x80 destination) holds the stack named through the E view: the
    // worker-versus-stack check at walk start refuses it, which also covers the copy destination.
    {
        auto memory = aliased();
        memory->Write32(at(0), 0x80000000);
        TokenEffects effects(*memory);
        memory->log.clear();
        WorkerWalkOptions options;
        options.stackLow   = kW2E + wl::kRecord + 0x10;
        options.stackBytes = 32;
        const auto result  = WalkWorkerTokens(*memory, effects, kW2, at(0), options);
        UNSCOPED_INFO("a worker whose record holds the stack named through another view is refused whole");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Stack && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
    }

    // A range output onto a later list word: the prescan refuses it however it is named, as it
    // read the old word and the guest would read the stored one.
    for (const std::uint32_t name : { kList + 4 * 3, kListA + 4 * 3, kListE + 4 * 3 })
    {
        auto memory = aliased();
        rangeEntries(*memory, name - 8, at(42) - 8, at(44) - 8);
        const auto scan = prescanned(*memory, kW, 0, 0);
        UNSCOPED_INFO(std::format("a range output at {:08X} on the next list word is refused by the prescan", name));
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Alias && memory->log.empty()));
    }

    // A span the walk uses must lie wholly inside one view of the SDK's table, or the call is
    // refused before any effect: across a view boundary the keys are not linear. `kView` maps
    // 0x80000000 + x and 0x90000000 + x to the same bytes; the region below spans the boundary.
    {
        const auto crossing = [&]
        {
            auto memory = fresh();
            memory->Map(0x8FFFFC00, 0x1000);
            memory->Alias(0x80000000, 0x90000000, 0x600);
            memory->Map(0x7FFFFC00, 0x400);
            return memory;
        };
        const auto refusedWhole = [&](FakeMemory& memory, TokenEffects& effects, const WorkerWalk& result, std::uint32_t cursor)
        {
            return result.end == WorkerWalkEnd::Refused && result.cursor == cursor && effects.events.empty() && memory.log.empty();
        };

        // The frame 0x80000100's stack span [frame-1024, frame+160) crosses into the 0x80000000 view,
        // and the worker 0x8FFFFFF0 names those bytes through the other.
        {
            auto memory = crossing();
            memory->Write32(at(0), 0x83000000);
            memory->Write32(at(1), kEnd);
            memory->Write32(0x8FFFFFF0 + wl::kEmptyList, kEnd);
            TokenEffects      effects(*memory);
            WorkerWalkOptions options;
            options.stackLow   = 0x80000100 - 1024;
            options.stackBytes = 1024 + 160;
            memory->log.clear();
            const auto result = WalkWorkerTokens(*memory, effects, 0x8FFFFFF0, at(0), options);
            UNSCOPED_INFO("frame 0x80000100 with worker 0x8FFFFFF0 is refused whole");
            CHECK((refusedWhole(*memory, effects, result, at(0)) && result.refusal == WorkerRefusal::Alias));
        }

        // The frame 0x90000200's span starts in the preceding view; an output at 0x80000298 names
        // the saved link register at 0x90000298.
        {
            auto memory = crossing();
            rangeEntries(*memory, 0x80000298 - 8, at(42) - 8, at(44) - 8);
            TokenEffects effects(*memory);
            effects.modelRange = true;
            WorkerWalkOptions options;
            options.stackLow   = 0x90000200 - 1024;
            options.stackBytes = 1024 + 160;
            memory->log.clear();
            const auto result = WalkWorkerTokens(*memory, effects, kW, at(0), options);
            UNSCOPED_INFO("frame 0x90000200 with a range output at 0x80000298 is refused whole");
            CHECK((refusedWhole(*memory, effects, result, at(0)) && result.refusal == WorkerRefusal::Alias));
        }

        // The worker 0x8FFFFF00's words end in the 0x90000000 view; an output at 0x80000074 names W+0x174.
        {
            auto memory = crossing();
            rangeEntries(*memory, 0x80000074 - 8, at(42) - 8, at(44) - 8);
            memory->Write32(0x8FFFFF00 + wl::kTileCount, 1);
            memory->Write32(0x8FFFFF00 + wl::kMask, 0x80000000U);
            TokenEffects effects(*memory);
            effects.modelRange = true;
            memory->log.clear();
            const auto result = WalkWorkerTokens(*memory, effects, 0x8FFFFF00, at(0), {});
            UNSCOPED_INFO("worker 0x8FFFFF00 with a range output at 0x80000074 is refused whole");
            CHECK((refusedWhole(*memory, effects, result, at(0)) && result.refusal == WorkerRefusal::Alias));
        }

        // A 0x80 whose source starts at 0x8FFFFF80 and runs into the 0x90000000 view, over a
        // destination at 0x80000040 (the worker 0x7FFFFFD4).
        {
            auto memory = crossing();
            memory->Write32(0x8FFFFF7C, 0x80000000);
            TokenEffects effects(*memory);
            memory->log.clear();
            const auto result = WalkWorkerTokens(*memory, effects, 0x7FFFFFD4, 0x8FFFFF7C, {});
            UNSCOPED_INFO("a 0x80 source at 0x8FFFFF80 crossing views over a destination at 0x80000040 is refused whole");
            CHECK(refusedWhole(*memory, effects, result, 0x8FFFFF7C));
        }

        // A token at 0x8FFFFFFC whose payload is at 0x90000000, and an earlier output at its
        // alias 0x80000000: the prescan refuses it.
        {
            auto memory = crossing();
            rangeEntries(*memory, 0x80000000 - 8, at(42) - 8, at(44) - 8);
            memory->Write32(at(3), 0x8FFFFFF8); // a link: the cursor becomes 0x8FFFFFFC
            memory->Write32(0x8FFFFFFC, 0x81000004);
            memory->Write32(0x90000000, 0x2000);
            const auto scan = prescanned(*memory, kW, 0, 0);
            UNSCOPED_INFO("a token at 0x8FFFFFFC with an earlier output at 0x80000000 is refused by the prescan");
            CHECK((scan.end == WorkerWalkEnd::Refused && memory->log.empty()));
        }
    }

    // An address no table entry holds (the last page of the 0xE view, 0xFFFFF000) is refused.
    {
        auto memory = fresh();
        memory->Map(0xFFFFF000, 0x400);
        memory->Write32(0xFFFFF000, 0x81000004);
        memory->Write32(0xFFFFF004, 0x2000);
        memory->Write32(0xFFFFF008, kEnd);
        TokenEffects effects(*memory);
        memory->log.clear();
        const auto result = WalkWorkerTokens(*memory, effects, kW, 0xFFFFF000, {});
        UNSCOPED_INFO("a list at 0xFFFFF000, in no table entry, is refused whole");
        CHECK((result.end == WorkerWalkEnd::Refused && result.cursor == 0xFFFFF000 && effects.events.empty() && memory->log.empty()));
    }

    // A tile count whose value is out of range is refused as bound, not unreadable.
    for (const std::uint32_t tiles : { 0U, 4097U })
    {
        auto memory = fresh();
        rangeEntries(*memory, at(40) - 8, at(42) - 8, at(44) - 8);
        memory->Write32(kW + wl::kTileCount, tiles);
        TokenEffects effects(*memory);
        const auto   result = stackWalk(*memory, effects);
        UNSCOPED_INFO(std::format("a range call with {} tiles is refused as bound", tiles));
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Bound && effects.events.empty() && memory->log.empty()));
    }

    // An unaligned copy that overlaps nothing is refused by the prescan as an unmodelled form.
    {
        auto memory = fresh();
        memory->Write32(kList + 2, 0x80000000);
        std::vector<WorkerStep> steps;
        TokenEffects            reachable(*memory);
        memory->log.clear();
        const auto scan = PrescanWorkerTokens(*memory, reachable, kW, kList + 2, 1000, &steps);
        UNSCOPED_INFO("an unaligned record copy is refused by the prescan as unmodelled");
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Unmodelled && memory->log.empty()));
    }

    // The prescan names the callee-stack address a refusal found unwritable.
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x81000004);
        memory->Write32(at(1), 0x2000);
        memory->Write32(at(2), kEnd);
        std::vector<WorkerStep> steps;
        TokenEffects            reachable(*memory);
        reachable.unreachable.push_back(WorkerCallee::Submit);
        const auto scan = PrescanWorkerTokens(*memory, reachable, kW, at(0), 1000, &steps);
        UNSCOPED_INFO("the prescan's callee-stack refusal carries the address");
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.address == 0x7A000000));
    }

    // The structure the walk reads must not lie on the stack it and its callees write: frame
    // 0x4007FF60, so the stack span is [0x4007FB60, 0x40080000).
    {
        const auto onStack = [&]
        {
            auto memory = fresh();
            memory->Map(0x4007FB00, 0x600);
            return memory;
        };
        WorkerWalkOptions options;
        options.stackLow   = 0x4007FF60 - 1024;
        options.stackBytes = 1024 + 160;

        // An empty range head at 0x4007FEF0 links to an empty head at 0x4007FFB8: the range callee
        // would store the frame address over the first head, which makes the second an entry.
        {
            auto memory = onStack();
            memory->Write32(at(0), 0x89000000);
            memory->Write32(at(1), 0x4007FEF0);
            memory->Write32(at(2), at(32));
            memory->Write32(at(3), kEnd);
            memory->Write32(0x4007FEF0, 0x4007FEF4);
            memory->Write32(0x4007FEF4, 0x4007FFB8);
            memory->Write32(0x4007FFB8, 0x4007FFBC);
            memory->Write32(0x4007FFBC, kEnd);
            memory->Write32(at(32), at(33));
            memory->Write32(at(33), kEnd);
            memory->Write32(kW + wl::kTileCount, 1);
            memory->Write32(kW + wl::kMask, 0x80000000U);
            TokenEffects effects(*memory);
            memory->log.clear();
            const auto result = WalkWorkerTokens(*memory, effects, kW, at(0), options);
            UNSCOPED_INFO("a range head on the stack is refused whole as stack");
            CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Stack && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
        }

        // A 0x80 at 0x4007FFB8 reads its record from the stack words above it.
        {
            auto memory = onStack();
            memory->Write32(0x4007FFB8, 0x80000000);
            TokenEffects effects(*memory);
            memory->log.clear();
            const auto result = WalkWorkerTokens(*memory, effects, kW, 0x4007FFB8, options);
            UNSCOPED_INFO("a 0x80 whose source is on the stack is refused whole as stack");
            CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Stack && result.cursor == 0x4007FFB8 && effects.events.empty() && memory->log.empty()));
        }
    }

    // The device block and the ring the callees write must be clear of the stack (frame
    // 0x40080000, so the span is [0x4007FC00, 0x400800A0)) and keyable.
    for (const auto& [deviceLow, ringLow, ringBytes, expected] : std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, WorkerRefusal>>{
             { 0x40100000, 0x40080060, 0x1000, WorkerRefusal::Stack },
             { 0x4007FF00, 0x40081000, 0x1000, WorkerRefusal::Stack },
             { 0x40100000, 0x8FFFFFF0, 0x100, WorkerRefusal::Alias },
             { 0x40100000, 0x40081000, 0x1000, WorkerRefusal::None } })
    {
        auto memory = fresh();
        memory->Map(0x4007FB00, 0x800);
        memory->Write32(at(0), 0x81000004);
        memory->Write32(at(1), 0x2000);
        memory->Write32(at(2), kEnd);
        TokenEffects      effects(*memory);
        WorkerWalkOptions options;
        options.stackLow            = 0x40080000 - 1024;
        options.stackBytes          = 1024 + 160;
        options.regions.deviceLow   = deviceLow;
        options.regions.deviceBytes = 0x5B10;
        options.regions.ringLow     = ringLow;
        options.regions.ringBytes   = ringBytes;
        memory->log.clear();
        const auto result = WalkWorkerTokens(*memory, effects, kW, at(0), options);
        UNSCOPED_INFO(std::format("device {:08X} ring {:08X}+{:X}: the walk's result names the shared span", deviceLow, ringLow, ringBytes));
        if (expected == WorkerRefusal::None)
            CHECK((result.end == WorkerWalkEnd::Returned && effects.events.size() == 3));
        else
            CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == expected && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));
        const auto scan = prescanned(*memory, kW, options.stackLow, options.stackBytes, options.regions);
        UNSCOPED_INFO("the prescan decides the same");
        CHECK((expected == WorkerRefusal::None ? scan.end == WorkerWalkEnd::Returned : (scan.end == WorkerWalkEnd::Refused && scan.refusal == expected)));
    }

    // An earlier 0x89's output over a range entry a later 0x89 reads: the prescan read the old
    // pointer, the guest would read the stored one.
    {
        auto memory = fresh();
        memory->Map(0x40022000, 0x400);
        memory->Write32(at(0), 0x89000000);
        memory->Write32(at(1), at(16));
        memory->Write32(at(2), at(32));
        memory->Write32(at(3), 0x89000000);
        memory->Write32(at(4), 0x40022000);
        memory->Write32(at(5), at(32));
        memory->Write32(at(6), kEnd);
        memory->Write32(at(16), at(21)); // one entry whose output lands on the later entry's pointer
        memory->Write32(at(17), 0x40022004 - 8);
        memory->Write32(at(21), kEnd);
        memory->Write32(0x40022000, 0x40022014); // the later head: one entry, its pointer at 0x40022004
        memory->Write32(0x40022004, at(40) - 8);
        memory->Write32(0x40022014, kEnd);
        memory->Write32(at(32), at(33));
        memory->Write32(at(33), kEnd);
        memory->Write32(kW + wl::kTileCount, 1);
        memory->Write32(kW + wl::kMask, 0x80000000U);
        const auto scan = prescanned(*memory, kW, 0, 0);
        UNSCOPED_INFO("an output over a later range entry is refused by the prescan as alias");
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Alias && memory->log.empty()));
    }

    // A span with no key is an alias even when it is also unwritable, and so is a tile span
    // that crosses views.
    {
        auto memory = fresh();
        memory->Map(0x8FFFFC00, 0x1000);
        rangeEntries(*memory, 0x8FFFFFFE - 8, at(42) - 8, at(44) - 8);
        memory->ReadOnly(0x8FFFFFFE);
        TokenEffects effects(*memory);
        memory->log.clear();
        const auto result = WalkWorkerTokens(*memory, effects, kW, at(0), {});
        UNSCOPED_INFO("a range output at 0x8FFFFFFE crossing views is refused as alias");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Alias && effects.events.empty() && memory->log.empty()));
    }
    {
        auto memory = fresh();
        memory->Map(0x8FFFFC00, 0x1000);
        rangeEntries(*memory, at(40) - 8, at(42) - 8, at(44) - 8);
        memory->Write32(0x8FFFFD00 + wl::kTileCount, 64);
        memory->Write32(0x8FFFFD00 + wl::kMask, 0x80000000U);
        TokenEffects effects(*memory);
        memory->log.clear();
        const auto result = WalkWorkerTokens(*memory, effects, 0x8FFFFD00, at(0), {});
        UNSCOPED_INFO("worker 0x8FFFFD00 with 64 tiles, whose record crosses views, is refused as alias");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Alias && effects.events.empty() && memory->log.empty()));
    }

    // A range that links back to itself is refused at the bound, not followed: the second
    // list's next word, a head's next word and a list that never reaches its end.
    for (const std::uint32_t shape : { 0U, 1U, 2U })
    {
        auto memory = fresh();
        rangeEntries(*memory, at(40) - 8, at(42) - 8, at(44) - 8);
        switch (shape)
        {
            case 0: // the second list's empty head links to itself
                memory->Write32(at(32), at(33));
                memory->Write32(at(33), at(32));
                break;
            case 1: // the first head's chain loops back
                memory->Write32(at(24), at(29));
                memory->Write32(at(29), at(16));
                break;
            case 2: // the first range's output would end the second list, but the walk reads the stale link first
                memory->Write32(at(32), at(33));
                memory->Write32(at(33), at(32));
                memory->Write32(at(17), at(33) - 8);
                break;
        }
        TokenEffects effects(*memory);
        effects.modelRange = true;
        const auto result  = stackWalk(*memory, effects);
        UNSCOPED_INFO(std::format("a self-linked or unbounded range (shape {}) is refused at the bound, with nothing stored", shape));
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Bound && result.cursor == at(0) && effects.events.empty() && memory->log.empty()));

        // The prescan reads through the same loops and gives the same answer.
        std::vector<WorkerStep> steps;
        TokenEffects            reachable(*memory);
        const auto              scan = PrescanWorkerTokens(*memory, reachable, kW, at(0), 1000, &steps, kStackLow, kStackBytes);
        UNSCOPED_INFO(std::format("the prescan refuses the same range (shape {}) at the bound and stores nothing", shape));
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Bound && memory->log.empty()));
    }

    {
        auto memory = fresh();
        rangeEntries(*memory, kStackLow + 4 - 8, at(42) - 8, at(44) - 8);
        std::vector<WorkerStep> steps;
        TokenEffects            reachable(*memory);
        const auto              scan = PrescanWorkerTokens(*memory, reachable, kW, at(0), 1000, &steps, kStackLow, kStackBytes);
        UNSCOPED_INFO("the prescan refuses a range store to the stack words, with the refusal named");
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Stack && scan.cursor == at(0)));
    }

    // The range preflight's storage is fixed at its budget: a long legal head runs, one past the
    // budget is refused at the bound, and neither allocates or throws.
    for (const std::uint32_t entries : { 1500U, 4000U, 5000U })
    {
        constexpr std::uint32_t kTargets = 0x50000000, kEntries = 0x50100000;
        auto                    memory = fresh();
        memory->Map(kTargets, 0x20000);
        memory->Map(kEntries, 0x20000);
        rangeLists(*memory, 16, 32);
        memory->Write32(at(0), 0x89000000);
        memory->Write32(at(1), kEntries);
        memory->Write32(at(2), at(32));
        memory->Write32(at(3), kEnd);
        memory->Write32(kW + wl::kMask, 0x80000000U);
        memory->Write32(kEntries, kEntries + 4 + 16 * entries);
        for (std::uint32_t i = 0; i < entries; ++i)
            memory->Write32(kEntries + 4 + 16 * i, kTargets + 8 * i - 8);
        memory->Write32(kEntries + 4 + 16 * entries, kEnd);
        TokenEffects effects(*memory);
        const auto   result = stackWalk(*memory, effects);
        UNSCOPED_INFO(std::format("a head of {} entries: runs within the budget, is refused as bound past it", entries));
        CHECK((entries <= 4000 ? (result.end == WorkerWalkEnd::Returned && effects.events.size() == 3)
                               : (result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Bound && effects.events.empty())));
    }

    // A refusal names the inaccessible address: a link into unmapped memory, a token's own field.
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x91000000); // a link word: the cursor becomes 0x91000004
        TokenEffects effects(*memory);
        const auto   result = walk(*memory, effects, at(0));
        UNSCOPED_INFO("a link to unmapped memory is refused as unreadable, naming the cursor as the address");
        CHECK((result.end == WorkerWalkEnd::Refused && result.refusal == WorkerRefusal::Unreadable && result.cursor == 0x91000004 && result.address == 0x91000004));

        auto wrapped = fresh();
        wrapped->Write32(at(0), 0xFFFFFFFC);
        TokenEffects none(*wrapped);
        const auto   wrap = walk(*wrapped, none, at(0));
        UNSCOPED_INFO("a link that wraps the 32-bit address leaves a cursor whose low word is 0, which is read as address 0");
        CHECK((wrap.end == WorkerWalkEnd::Refused && wrap.refusal == WorkerRefusal::Unreadable && wrap.cursor == 0x100000000ULL && wrap.address == 0));

        auto field = fresh();
        field->Write32(at(0), 0x86000000);
        field->Hole(kW + wl::kFlags);
        TokenEffects holes(*field);
        const auto   hole = walk(*field, holes, at(0));
        UNSCOPED_INFO("a token whose worker field is unreadable names that field");
        CHECK((hole.end == WorkerWalkEnd::Refused && hole.refusal == WorkerRefusal::Unreadable && hole.cursor == at(0) && hole.address == kW + wl::kFlags));
    }

    // r31 is a 64-bit register: the high half rides through adds and returns whole.
    {
        auto memory = fresh();
        memory->Write32(at(0), 0x81000004);
        memory->Write32(at(1), 0x2000);
        memory->Write32(at(2), kEnd);
        TokenEffects effects(*memory);
        const auto   result = WalkWorkerTokens(*memory, effects, kW, (std::uint64_t{ 0x12 } << 32) | at(0));
        UNSCOPED_INFO("the cursor returns at full width, the 0x81 add carries the high half");
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == ((std::uint64_t{ 0x12 } << 32) | at(2)) && effects.live == std::vector<std::uint64_t>{ (std::uint64_t{ 0x12 } << 32) | at(0) }));

        auto clear = fresh();
        clear->Write32(at(0), 0x00010004);
        TokenEffects none(*clear);
        const auto   first = WalkWorkerTokens(*clear, none, kW, (std::uint64_t{ 0x7 } << 32) | at(0));
        UNSCOPED_INFO("a first word with bit 31 clear returns the full-width entry cursor");
        CHECK((first.end == WorkerWalkEnd::Returned && first.cursor == ((std::uint64_t{ 0x7 } << 32) | at(0))));

        auto link = fresh();
        link->Write32(at(0), 0xFFFFFFFF);
        TokenEffects follow(*link);
        const auto   linked = walk(*link, follow, at(0));
        UNSCOPED_INFO("a link of 0xFFFFFFFF makes the cursor 0x100000003, read at its low word");
        CHECK((linked.end == WorkerWalkEnd::Refused && linked.cursor == 0x100000003ULL));
    }

    // The prescan: read only, the callees modelled, the words it read recorded.
    const auto twoTiles = [&](FakeMemory& memory)
    {
        memory.Write32(at(0), 0x80000000);
        for (std::uint32_t i = 1; i <= 62; ++i)
            memory.Write32(at(i), 0x5000 + i);
        memory.Write32(at(2), 2);
        memory.Write32(at(63), 0x86000000);
        memory.Write32(at(64), 0x81000010);
        memory.Write32(at(65), 0x2000);
        memory.Write32(at(66), 0x87000000);
        memory.Write32(at(67), kEnd);
    };
    {
        auto memory = fresh();
        twoTiles(*memory);
        TokenEffects            stack(*memory);
        std::vector<WorkerStep> steps;
        memory->log.clear();
        const auto scan = PrescanWorkerTokens(*memory, stack, kW, at(0), 64, &steps);
        UNSCOPED_INFO("the prescan of a recorded two-tile replay reads eight words and stores nothing");
        CHECK((scan.end == WorkerWalkEnd::Returned && scan.cursor == at(67) && memory->log.empty() && stack.events.empty()));
        CHECK((steps == std::vector<WorkerStep>{ { at(0), 0x80000000 }, { at(63), 0x86000000 }, { at(64), 0x81000010 }, { at(66), 0x87000000 }, { at(63), 0x86000000 }, { at(64), 0x81000010 }, { at(66), 0x87000000 }, { at(67), kEnd } }));
        UNSCOPED_INFO("the prescan's copy reached its overlay only: the worker is untouched");
        CHECK((memory->Word(kW + wl::kTileCount) == 0 && memory->Word(kW + wl::kTile) == 0));

        UNSCOPED_INFO("a walk over the same memory runs to the end");
        TokenEffects effects(*memory);
        effects.realCopy  = true;
        const auto result = WalkWorkerTokens(*memory, effects, kW, at(0));
        CHECK((result.end == WorkerWalkEnd::Returned && result.cursor == at(67)));

        auto changed = fresh();
        twoTiles(*changed);
        TokenEffects after(*changed);
        after.realCopy = true;
        changed->Write32(at(65), 0x3000); // a payload word the prescan read as 0x2000: the walk uses the live one
        const auto taken = WalkWorkerTokens(*changed, after, kW, at(0));
        UNSCOPED_INFO("a taken token with a changed payload is walked as it is now");
        CHECK((taken.end == WorkerWalkEnd::Returned && taken.cursor == at(67) && after.events[5].first == "submit 10 00003000"));

        auto replaced = fresh();
        twoTiles(*replaced);
        TokenEffects later(*replaced);
        later.realCopy = true;
        replaced->Write32(at(66), 0x8A000000);
        const auto refused = WalkWorkerTokens(*replaced, later, kW, at(0));
        UNSCOPED_INFO("a live word that is not a taken token ends the walk at its own cursor, after the earlier words ran");
        CHECK((refused.end == WorkerWalkEnd::Refused && refused.refusal == WorkerRefusal::Token8A && refused.cursor == at(66)));

        TokenEffects            tight(*memory);
        std::vector<WorkerStep> some;
        const auto              bounded = PrescanWorkerTokens(*memory, tight, kW, at(0), 3, &some);
        UNSCOPED_INFO("a prescan past its step limit is refused as bound");
        CHECK((bounded.end == WorkerWalkEnd::Refused && bounded.refusal == WorkerRefusal::Bound && some.size() == 3));
    }

    for (const std::uint32_t word : { 0x82000000U, 0x8A000000U, 0x8C000001U, 0x8E000010U })
    {
        auto memory = fresh();
        twoTiles(*memory);
        memory->Write32(at(66), word);
        TokenEffects            stack(*memory);
        std::vector<WorkerStep> steps;
        memory->log.clear();
        const auto scan = PrescanWorkerTokens(*memory, stack, kW, at(0), 64, &steps);
        UNSCOPED_INFO(std::format("a list holding {:08X} is refused by the prescan before any store", word));
        CHECK((scan.end == WorkerWalkEnd::Refused && memory->log.empty() && stack.events.empty()));
    }

    {
        // The mask the refresh computes steers 0x88: W30 with bit 30 gives 0x15555555.
        for (const auto [selector, expectHit] : std::vector<std::pair<std::uint32_t, bool>>{ { 1, true }, { 2, false } })
        {
            auto memory = fresh();
            memory->Write32(at(0), 0x83000000);
            memory->Write32(at(1), 0x88000000);
            memory->Write32(at(2), selector);
            memory->Write32(at(3), kEnd);
            TokenEffects            stack(*memory);
            std::vector<WorkerStep> steps;
            const auto              scan = PrescanWorkerTokens(*memory, stack, kW, at(0), 16, &steps);
            UNSCOPED_INFO(std::format("the prescan models the refreshed mask: selector {:X} {}", selector, expectHit ? "hits" : "misses"));
            CHECK((scan.end == WorkerWalkEnd::Returned && steps.size() == 3 && steps.back() == WorkerStep{ expectHit ? kW + wl::kEmptyList : at(3), kEnd }));
        }
    }

    {
        // A record whose copy overlaps its own source cannot be modelled.
        auto memory = fresh();
        memory->Write32(kW + 0x68, 0x80000000);
        memory->log.clear();
        TokenEffects            stack(*memory);
        std::vector<WorkerStep> steps;
        const auto              scan = PrescanWorkerTokens(*memory, stack, kW, kW + 0x68, 16, &steps);
        UNSCOPED_INFO("a 0x80 whose copy overlaps its source is refused by the prescan as alias");
        CHECK((scan.end == WorkerWalkEnd::Refused && scan.refusal == WorkerRefusal::Alias && memory->log.empty()));
    }
}

void consumeNamesAndCounts()
{
    UNSCOPED_INFO("native_ring_consume_publish is on by default, and needs published stubs");
    CHECK((RingConsumeCvar() && !RingConsumePublishRequested()));
    // Every refusal has a distinct nonempty name.
    for (std::size_t i = 0; i < kRingConsumeRefusalNames.size(); ++i)
    {
        UNSCOPED_INFO("refusal names are nonempty");
        CHECK(!kRingConsumeRefusalNames[i].empty());
        for (std::size_t j = i + 1; j < kRingConsumeRefusalNames.size(); ++j)
        {
            UNSCOPED_INFO("refusal names are distinct");
            CHECK(kRingConsumeRefusalNames[i] != kRingConsumeRefusalNames[j]);
        }
    }
    (void)TakeRingConsumeCounts();
    CountRingConsumeFault("unit_step");
    CountRingConsumeCpuFence();
    CountRingConsumeRecording();
    const auto fields = FormatRingConsumeCounts(TakeRingConsumeCounts());
    UNSCOPED_INFO("consume fields: " + fields);
    CHECK(fields == " rc_fault=1 rc_publish_original_cpu_fence=1 rc_recording_original=1");
    UNSCOPED_INFO("a take resets the consume counts");
    CHECK(FormatRingConsumeCounts(TakeRingConsumeCounts()).empty());
}

// The entry invariants count each field separately, and legitimate states count none.
void entryInvariantsCountPerField()
{
    const auto invariants = []
    {
        const auto counts = TakeRingConsumeCounts();
        return counts.invariant;
    };
    using Counts = std::array<std::uint64_t, kRingInvariants>;
    auto memory  = makeConsumeDevice();
    memory->Write32(kG + kNextFence, 0x11);
    memory->Write32(kG + kWorkerPending, 0);
    PublishConsumePlan plan;
    setPublishFields(*memory, kRing + 0x108, kRing + 0x100);
    (void)TakeRingConsumeCounts();
    UNSCOPED_INFO("a consistent entry counts no violation");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::None && CheckPublishEntry(*memory, kG, plan) == 0 && invariants() == Counts{}));

    // A wrapped or reset cursor and a worker-owned ring are legitimate: N nonzero is no violation.
    memory->Write32(kG + kWorkerPending, 9);
    setPublishFields(*memory, kRing + 0x20, kRing + 0x24);
    UNSCOPED_INFO("S == C + 4 and a nonzero pending count are legitimate");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::None && CheckPublishEntry(*memory, kG, plan) == 0 && CheckSubmitEntry(*memory, kG) == 0 && invariants() == Counts{}));

    // S past C + 4.
    setPublishFields(*memory, kRing + 0x20, kRing + 0x28);
    UNSCOPED_INFO("S past C + 4 is one violation");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::None && CheckPublishEntry(*memory, kG, plan) == 1));
    auto counts = invariants();
    UNSCOPED_INFO("cursor_order alone");
    CHECK((counts[static_cast<std::size_t>(RingInvariant::CursorOrder)] == 1 && std::accumulate(counts.begin(), counts.end(), std::uint64_t{ 0 }) == 1));

    // The hard limit G+0x34 bounds the command buffer; zero means the device has set none.
    memory->Write32(kG + kHardLimit, kRing + 0x100);
    setPublishFields(*memory, kRing + 0x108, kRing + 0x100);
    UNSCOPED_INFO("a cursor past the hard limit is one violation");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::None && CheckPublishEntry(*memory, kG, plan) == 1));
    counts = invariants();
    UNSCOPED_INFO("cursor_extent alone for a cursor past the hard limit");
    CHECK((counts[static_cast<std::size_t>(RingInvariant::CursorExtent)] == 1 && std::accumulate(counts.begin(), counts.end(), std::uint64_t{ 0 }) == 1));
    setPublishFields(*memory, kRing + 0x20, kRing + 0x24);
    UNSCOPED_INFO("a cursor inside the hard limit is no violation");
    CHECK((PlanPublishConsume(*memory, kG, PublishBranch::Submit, plan) == RingConsumeRefusal::None && CheckPublishEntry(*memory, kG, plan) == 0 && invariants() == Counts{}));
    PublishConsumePlan pastStart = plan;
    pastStart.start              = kRing + 0x104;
    pastStart.next               = std::uint64_t{ kRing } + 0x108;
    UNSCOPED_INFO("S and C past the hard limit are two violations");
    CHECK(CheckPublishEntry(*memory, kG, pastStart) == 2);
    counts = invariants();
    UNSCOPED_INFO("start_extent and cursor_extent past the hard limit");
    CHECK((counts[static_cast<std::size_t>(RingInvariant::StartExtent)] == 1 && counts[static_cast<std::size_t>(RingInvariant::CursorExtent)] == 1));

    // Mapped storage below the hard limit that is not the command buffer's allocation counts
    // too. S never exceeds C + 4, so a cursor outside the allocation takes its start with it.
    PublishConsumePlan unrelated = plan;
    unrelated.cursor             = kG + 0x100;
    unrelated.next               = std::uint64_t{ kG } + 0x104;
    unrelated.start              = kG + 0x100;
    UNSCOPED_INFO("C and S in unrelated mapped storage are two violations");
    CHECK(CheckPublishEntry(*memory, kG, unrelated) == 2);
    counts = invariants();
    UNSCOPED_INFO("cursor_extent and start_extent for a cursor and start outside the command buffer allocation");
    CHECK((counts[static_cast<std::size_t>(RingInvariant::CursorExtent)] == 1 && counts[static_cast<std::size_t>(RingInvariant::StartExtent)] == 1 && std::accumulate(counts.begin(), counts.end(), std::uint64_t{ 0 }) == 2));
    unrelated.cursor = kRing + 0x20;
    unrelated.next   = std::uint64_t{ kRing } + 0x24;
    UNSCOPED_INFO("S in unrelated mapped storage is one violation");
    CHECK(CheckPublishEntry(*memory, kG, unrelated) == 1);
    counts = invariants();
    UNSCOPED_INFO("start_extent alone for a start outside the command buffer allocation");
    CHECK((counts[static_cast<std::size_t>(RingInvariant::StartExtent)] == 1 && std::accumulate(counts.begin(), counts.end(), std::uint64_t{ 0 }) == 1));
    unrelated.start = kRing + 0x20;
    UNSCOPED_INFO("C and S inside the command buffer allocation count nothing");
    CHECK((CheckPublishEntry(*memory, kG, unrelated) == 0 && invariants() == Counts{}));
    unrelated.cursor = kG + 0x100;
    unrelated.next   = std::uint64_t{ kG } + 0x104;
    unrelated.start  = kG + 0x100;
    memory->Write32(kG + kHardLimit, 0);
    UNSCOPED_INFO("with no hard limit there is no allocation to check against");
    CHECK((CheckPublishEntry(*memory, kG, unrelated) == 0 && invariants() == Counts{}));

    // C and S outside the mapped storage.
    PublishConsumePlan unmapped;
    unmapped.branch = PublishBranch::Submit;
    unmapped.cursor = 0x40090000;
    unmapped.start  = 0x40090000;
    unmapped.next   = std::uint64_t{ 0x40090000 } + 4;
    UNSCOPED_INFO("unmapped C and S are two violations");
    CHECK(CheckPublishEntry(*memory, kG, unmapped) == 2);
    counts = invariants();
    UNSCOPED_INFO("cursor_extent and start_extent");
    CHECK((counts[static_cast<std::size_t>(RingInvariant::CursorExtent)] == 1 && counts[static_cast<std::size_t>(RingInvariant::StartExtent)] == 1));

    // An even or unreadable F, and an unreadable N, on Submit's own check.
    memory->Write32(kG + kNextFence, 0x12);
    UNSCOPED_INFO("an even F is one violation");
    CHECK(CheckSubmitEntry(*memory, kG) == 1);
    memory->Hole(kG + kNextFence);
    memory->Hole(kG + kWorkerPending);
    UNSCOPED_INFO("an unreadable F and N are two violations");
    CHECK(CheckSubmitEntry(*memory, kG) == 2);
    counts = invariants();
    UNSCOPED_INFO("fence_parity and pending_unreadable");
    CHECK((counts[static_cast<std::size_t>(RingInvariant::FenceParity)] == 2 && counts[static_cast<std::size_t>(RingInvariant::PendingUnreadable)] == 1));

    // The list cursor past its capacity matters only for a tiled segment with q != 0.
    memory = makeConsumeDevice();
    memory->Write32(kG + kNextFence, 0x11);
    PublishConsumePlan tiled;
    tiled.branch    = PublishBranch::Tiling;
    tiled.cursor    = kRing + 0x2C;
    tiled.start     = kRing;
    tiled.next      = std::uint64_t{ kRing } + 0x30;
    tiled.count     = 12;
    tiled.listEnd   = kList + 0x20;
    tiled.listLimit = kList + 0x10;
    (void)TakeRingConsumeCounts();
    UNSCOPED_INFO("list_capacity for a segment");
    CHECK((CheckPublishEntry(*memory, kG, tiled) == 1 && invariants()[static_cast<std::size_t>(RingInvariant::ListCapacity)] == 1));
    // The growth helper provides the capacity, so a cursor it will fix is no violation.
    tiled.growth = true;
    UNSCOPED_INFO("list_capacity: the growth helper runs");
    CHECK((CheckPublishEntry(*memory, kG, tiled) == 0 && invariants() == Counts{}));
    // E + 8 is a full-width sum: a 32-bit wrap that skips the helper is a violation.
    tiled.growth    = false;
    tiled.listEnd   = 0xFFFFFFFC;
    tiled.listLimit = 0xFFFFFFFF;
    UNSCOPED_INFO("list_capacity: E + 8 wraps without the growth helper");
    CHECK((CheckPublishEntry(*memory, kG, tiled) == 1 && invariants()[static_cast<std::size_t>(RingInvariant::ListCapacity)] == 1));
    tiled.growth = true;
    UNSCOPED_INFO("list_capacity: the growth helper covers the wrap");
    CHECK((CheckPublishEntry(*memory, kG, tiled) == 0 && invariants() == Counts{}));
    tiled.growth    = false;
    tiled.listEnd   = kList + 0x20;
    tiled.listLimit = kList + 0x10;
    tiled.count     = 0;
    UNSCOPED_INFO("q == 0 reads no list state");
    CHECK((CheckPublishEntry(*memory, kG, tiled) == 0 && invariants() == Counts{}));
    const auto fields = FormatRingConsumeCounts([&]
                                                {
                                                    NoteRingInvariant(RingInvariant::FenceParity, kG, 2);
                                                    return TakeRingConsumeCounts();
                                                }());
    UNSCOPED_INFO("invariant field name: " + fields);
    CHECK(fields == " rc_invariant_fence_parity=1");
}

#endif

// The worker kick's queue depth and the census field format, as the census reads them.
void workerCensusSamples()
{
    constexpr std::uint32_t kThread = 0x40030000;
    auto                    memory  = makeDevice();
    memory->Map(kThread, 0x200);

    const auto setQueue = [&](std::uint8_t cpu, std::uint32_t pushed, std::uint32_t popped)
    {
        memory->Write8(kThread + kThreadCpuIndex, cpu);
        const auto queue = kG + kWorkerQueueBase + kWorkerQueueStride * cpu;
        memory->Write32(queue + kWorkerQueuePushed, pushed);
        memory->Write32(queue + kWorkerQueuePopped, popped);
    };
    setQueue(0, 7, 7);
    UNSCOPED_INFO("an empty queue has depth 0");
    CHECK(WorkerQueueDepth(*memory, kThread) == 0U);
    setQueue(3, 12, 9);
    UNSCOPED_INFO("the depth is the guest's Q38 - Q3C for the calling CPU's queue");
    CHECK(WorkerQueueDepth(*memory, kThread) == 3U);
    setQueue(5, 0, 1);
    UNSCOPED_INFO("a pop count past the push count wraps as the guest's 32-bit difference");
    CHECK(WorkerQueueDepth(*memory, kThread) == 0xFFFFFFFFU);
    UNSCOPED_INFO("an unreadable thread block is unreadable");
    CHECK(!WorkerQueueDepth(*memory, 0x10).has_value());
    memory->Write8(kThread + kThreadCpuIndex, 0xFF);
    UNSCOPED_INFO("a queue past the device is unreadable");
    CHECK(!WorkerQueueDepth(*memory, kThread).has_value());
    memory->Write8(kThread + kThreadCpuIndex, 0);
    memory->Write32(kCell, 0);
    UNSCOPED_INFO("an unpublished device is unreadable, never a read at zero");
    CHECK(!WorkerQueueDepth(*memory, kThread).has_value());

#if REREVVED_DEVELOPER
    (void)TakeCensusCounts();
    for (const std::uint32_t word : { 0x80000000U, 0x8E000001U, 0x8F000000U, 0xC0000000U, 0x8C000000U, 0xFFFFFFFFU, 0x00010004U })
        CountCensusHandlerToken(word);
    for (const std::uint32_t word : { 0x8C000000U, 0x8D000000U, 0x00010004U, 0xC0001234U, 0xC0000000U, 0x83000000U, 0x8C000001U })
    {
        const auto kind   = ClassifyListWord(word);
        auto       target = WorkerTarget::None;
        if (kind == ListWord::Install8C)
            target = WorkerTarget::Zero;
        else if (kind == ListWord::Install8D)
            target = WorkerTarget::Set;
        CountCensusListWord(word, target);
    }
    CountCensusListWord(0x8C000000U, WorkerTarget::Unreadable);
    CountCensusListWord(std::nullopt, WorkerTarget::None);
    for (const std::uint32_t depth : { 0U, 1U, 2U, 3U, 4U, 5U, 0xFFFFFFFFU })
        CountCensusWorkerDepth(depth);
    CountCensusWorkerDepth(std::nullopt);
    const auto fields = FormatCensusCounts(TakeCensusCounts());
    UNSCOPED_INFO("the census fields: " + fields);
    CHECK(fields ==
          " n5_token_80=1 n5_token_8c=1 n5_token_8e=1 n5_token_other=1 n5_token_link=2 n5_token_terminator=1"
          " n5_list_8c=2 n5_list_8d=1 n5_list_block=1 n5_list_link=1 n5_list_terminator=1 n5_list_other=2 n5_list_unreadable=1"
          " n5_list_8c_target_zero=1 n5_list_8c_target_unreadable=1 n5_list_8d_target_set=1"
          " n5_depth_worker_kick_0=1 n5_depth_worker_kick_1=1 n5_depth_worker_kick_2=1 n5_depth_worker_kick_3=1"
          " n5_depth_worker_kick_4plus=1 n5_depth_worker_kick_inconsistent=2 n5_depth_worker_kick_unreadable=1");
    UNSCOPED_INFO("a take clears the worker counts");
    CHECK(FormatCensusCounts(TakeCensusCounts()).empty());
#endif
}

} // namespace

TEST_CASE("ring_stubs", "[ctest][ring-stubs]")
{
    layoutCheckClassifiesDevices();
    fenceFieldsLeaveTheBlockToTheLedger();
    ledgerReleasesTheStubbedFence();
    ledgerRunsTheStubbedCallback();
    fallbackStillProducesTheCallback();
    flipWaitsAreSatisfied();
    workerKickThroughDirectSubmit();
    recoveryKeepsOneWriter();
    helpersMirrorTheOriginals();
    endTilingHelpersMirrorTheOriginal();
    preSwapPlansTheFlip();
    countsFormatTimingFields();
    servicesGateTheStubs();
    diagnosticOutputsPreserveHelperOperations();
    workerCensusSamples();
#if REREVVED_DEVELOPER
    publishPlanSubmitAndStarved();
    publishPlanTilingCounts();
    publishPlanTilingGrowth();
    publishPlanRefusals();
    publishTailMatchesTheOriginal();
    tilingSegmentStoresInOrder();
    submitPlanRefusals();
    pendingAndTokenStores();
    cpuFenceModeAndFencePredicate();
    consumeNamesAndCounts();
    beginTilingConsume();
    guestViewKeys();
    workerTokenWalk();
    entryInvariantsCountPerField();
#endif
}

// Child of servicesGateTheStubs: exits 0 when an unregistered runner stubs nothing
// and names its Original.
REREVVED_HELPER_COMMAND(ringStubsNoRunner, "ring-stubs.no-runner")
{
    (void)args;
    PPCContext ctx{};
#if REREVVED_DEVELOPER
    REXCVAR_SET(native_original_census, true);
#endif
    rerevved::gpu::guest_d3d::RegisterRingStubRunner(nullptr);
    if (rerevved::gpu::guest_d3d::RunRingStub(0x8269C588, ctx, nullptr))
        return 1;
#if REREVVED_DEVELOPER
    using namespace rerevved::gpu::guest_d3d;
    const auto counts = TakeCensusCounts();
    return counts.original[static_cast<std::size_t>(CensusEntry::Flush)][static_cast<std::size_t>(CensusCause::Exception)] == 1 ? 0 : 1;
#else
    return 0;
#endif
}
