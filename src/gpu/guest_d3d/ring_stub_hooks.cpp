#include "ring_stubs.h"

#include "developer_hooks.h"
#include "gpu/completion/guest_progress_hooks.h"
#include "guest_memory.h"
#include "indexed_buffer_consume.h"
#include "original_census.h"
#include "set_predication_consume.h"

#if REREVVED_DEVELOPER
#include "original_residue_probe.h"
#include "tiling_restore_consume.h"
#endif

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <span>
#include <stdexcept>
#include <thread>

// Generated originals the stubs call or fall back to. The route trace owns the
// raw wrappers of the RingStubEntry addresses and of 0x8269BE70; the census
// owns 0x8269CD20; this file owns the others.
REX_EXTERN(__imp__sub_8269C400);
REX_EXTERN(__imp__sub_8269BD98);
REX_EXTERN(__imp__sub_826A9BA0);
REX_EXTERN(__imp__sub_826AC0A8);
REX_EXTERN(__imp__sub_826AC218);
REX_EXTERN(__imp__sub_826AB740);
REX_EXTERN(__imp__sub_8269B118);
#if REREVVED_DEVELOPER
REX_EXTERN(__imp__sub_8269B0E0);
#endif
REX_EXTERN(sub_8269C400);
REX_EXTERN(sub_8269C588);
REX_EXTERN(sub_8269BD98);
REX_EXTERN(sub_8269BCA8);
REX_EXTERN(sub_8269BE70);
REX_EXTERN(sub_8269BF40);
REX_EXTERN(sub_8269CD20);
REX_EXTERN(sub_8269B818);
REX_EXTERN(sub_8269B508);
REX_EXTERN(sub_8269B118);
#if REREVVED_DEVELOPER
REX_EXTERN(sub_8269B550);
REX_EXTERN(sub_8269C170);
REX_EXTERN(sub_8269C270);
REX_EXTERN(sub_8269C3E0);
REX_EXTERN(sub_8269B0E0);
REX_EXTERN(sub_8269B900);
REX_EXTERN(sub_827F8550);
REX_EXTERN(sub_826AB360);
REX_EXTERN(sub_826AB160);
REX_EXTERN(__imp__KfAcquireSpinLock);
REX_EXTERN(__imp__KfReleaseSpinLock);
REX_EXTERN(sub_826AAEC0);
REX_EXTERN(__imp__KeSetEvent);
#endif

void ObserveDecodedSwapInterval(PPCRegister& r11, PPCRegister& r31);

namespace rerevved::gpu::guest_d3d
{

namespace
{

using namespace ring_layout;

class GuestMemory final : public IRingStubMemory
{
public:
    std::optional<std::uint32_t> Read32(std::uint32_t address) override
    {
        auto* memory = access(address, 4, rex::memory::PageAccess::kReadOnly);
        if (!memory)
            return std::nullopt;
        std::uint32_t raw = 0;
        std::memcpy(&raw, memory->TranslateVirtual<const std::uint8_t*>(address), sizeof(raw));
        return rex::byte_swap(raw);
    }

    std::optional<std::uint8_t> Read8(std::uint32_t address) override
    {
        auto* memory = access(address, 1, rex::memory::PageAccess::kReadOnly);
        if (!memory)
            return std::nullopt;
        return *memory->TranslateVirtual<const std::uint8_t*>(address);
    }

    bool Write32(std::uint32_t address, std::uint32_t value) override
    {
        auto* memory = access(address, 4, rex::memory::PageAccess::kReadWrite);
        if (!memory)
            return false;
        const std::uint32_t raw = rex::byte_swap(value);
        std::memcpy(memory->TranslateVirtual<std::uint8_t*>(address), &raw, sizeof(raw));
        // Each guest word lands before the next, as the original's stores do.
        std::atomic_thread_fence(std::memory_order_release);
        return true;
    }

    bool Write64(std::uint32_t address, std::uint64_t value)
    {
        auto* memory = access(address, 8, rex::memory::PageAccess::kReadWrite);
        if (!memory)
            return false;
        const std::uint64_t raw = rex::byte_swap(value);
        std::memcpy(memory->TranslateVirtual<std::uint8_t*>(address), &raw, sizeof(raw));
        std::atomic_thread_fence(std::memory_order_release);
        return true;
    }

    bool Write8(std::uint32_t address, std::uint8_t value) override
    {
        auto* memory = access(address, 1, rex::memory::PageAccess::kReadWrite);
        if (!memory)
            return false;
        *memory->TranslateVirtual<std::uint8_t*>(address) = value;
        return true;
    }

    std::optional<std::uint64_t> Exchange64(std::uint32_t address, std::uint64_t value) override
    {
        auto* memory = (address & 7) == 0 ? access(address, 8, rex::memory::PageAccess::kReadWrite) : nullptr;
        if (!memory)
            return std::nullopt;
        // The ldarx/stdcx. loop of 0x8269B3F8, against other guest writers of the range.
        std::atomic_ref<std::uint64_t> word(*memory->TranslateVirtual<std::uint64_t*>(address));
        return rex::byte_swap(word.exchange(rex::byte_swap(value), std::memory_order_acq_rel));
    }

    std::optional<std::uint32_t> Physical(std::uint32_t address) override
    {
        auto* memory = access(address, 4, rex::memory::PageAccess::kReadOnly);
        if (!memory)
            return std::nullopt;
        const auto physical = memory->GetPhysicalAddress(address);
        if (physical == UINT32_MAX)
            return std::nullopt;
        return physical;
    }

    bool Writable32(std::uint32_t address) override
    {
        return access(address, 4, rex::memory::PageAccess::kReadWrite) != nullptr;
    }

    bool WritableRange(std::uint32_t address, std::uint32_t size)
    {
        return size != 0 && access(address, size, rex::memory::PageAccess::kReadWrite) != nullptr;
    }

    std::optional<RingAllocation> Allocation(std::uint32_t address) override
    {
        auto*                           memory = access(address, 4, rex::memory::PageAccess::kReadOnly);
        auto*                           heap   = memory ? memory->LookupHeap(address) : nullptr;
        rex::memory::HeapAllocationInfo info{};
        if (!heap || !heap->QueryRegionInfo(address, &info) || !info.state || !info.allocation_size)
            return std::nullopt;
        return RingAllocation{ info.allocation_base, info.allocation_size };
    }

private:
    static rex::memory::Memory* access(std::uint32_t address, std::uint32_t size, rex::memory::PageAccess needed)
    {
        auto* kernel = rex::system::kernel_state();
        auto* memory = kernel ? kernel->memory() : nullptr;
        if (!memory || address < 0x10000 || address > 0xFFFFFFFFU - (size - 1))
            return nullptr;
        const auto last = address + size - 1;
        auto*      heap = memory->LookupHeap(address);
        if (!heap || memory->LookupHeap(last) != heap)
            return nullptr;
        const auto granted = static_cast<unsigned>(heap->QueryRangeAccess(address, last));
        return (granted & static_cast<unsigned>(needed)) == static_cast<unsigned>(needed) ? memory : nullptr;
    }
};

GuestMemory guestMemory;

// Reads: the physical views (0xA0000000 and up) share pages but each heap's table records only the
// allocating view, and the title reads the lists through another view, so a physical-view read needs
// a heap and a guarded copy. Writes keep the heap-table rule: a guarded store is unsafe against the write watch.
class WalkMemory final : public IRingStubMemory
{
public:
    std::optional<std::uint32_t> Read32(std::uint32_t address) override
    {
        std::array<std::uint8_t, 4> bytes{};
        if (!read(address, bytes))
            return std::nullopt;
        return (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
    }

    std::optional<std::uint8_t> Read8(std::uint32_t address) override
    {
        std::array<std::uint8_t, 1> bytes{};
        if (!read(address, bytes))
            return std::nullopt;
        return bytes[0];
    }

    bool Write32(std::uint32_t address, std::uint32_t value) override
    {
        return guestMemory.Write32(address, value);
    }

    bool Write8(std::uint32_t address, std::uint8_t value) override
    {
        return guestMemory.Write8(address, value);
    }

    std::optional<std::uint64_t> Exchange64(std::uint32_t address, std::uint64_t value) override
    {
        return guestMemory.Exchange64(address, value);
    }

    std::optional<std::uint32_t> Physical(std::uint32_t address) override
    {
        return guestMemory.Physical(address);
    }

    bool Writable32(std::uint32_t address) override
    {
        return guestMemory.Writable32(address);
    }

private:
    static bool read(std::uint32_t address, std::span<std::uint8_t> bytes)
    {
        auto* kernel = rex::system::kernel_state();
        auto* memory = kernel ? kernel->memory() : nullptr;
        if (!memory || !address || address > UINT32_MAX - bytes.size())
            return false;
        const auto last = address + static_cast<std::uint32_t>(bytes.size() - 1);
        auto*      heap = memory->LookupHeap(address);
        if (!heap || memory->LookupHeap(last) != heap)
            return false;
#if defined(_WIN32)
        constexpr std::uint32_t kTableFree = 0xA0000000;
#else
        constexpr std::uint32_t kTableFree = 0xFFFFFFFF;
#endif
        if (address < kTableFree && !(static_cast<unsigned>(heap->QueryRangeAccess(address, last)) & static_cast<unsigned>(rex::memory::PageAccess::kReadOnly)))
            return false;
        return CopyGuestGuarded(bytes.data(), memory->TranslateVirtual<const std::uint8_t*>(address), bytes.size());
    }
};

WalkMemory walkMemory;

std::array<std::atomic<bool>, kRingStubCount> loggedStubbed{};
std::array<std::atomic<bool>, kRingStubCount> loggedOriginal{};
std::atomic<std::uint32_t>&                   validatedDevice = ringStubsValidatedDevice;

std::string FieldName(RingStub stub)
{
    const auto index = static_cast<std::size_t>(stub);
    return std::string(index < kFirstTilingCounter ? "stub_" : "") + std::string(kRingStubNames[index]);
}

// A mismatch disables the stubs for the session; a call that is not served counts as that stub's Original call.
bool ready(std::uint32_t g, RingStub stub, std::uint32_t site, [[maybe_unused]] OriginalResidueReadiness* diagnostic = nullptr, IRingStubMemory& memory = guestMemory)
{
    if (validatedDevice.load(std::memory_order_acquire) == g)
    {
#if REREVVED_DEVELOPER
        if (diagnostic)
            *diagnostic = OriginalResidueReadiness::Cached;
#endif
        return true;
    }
    const auto check = CheckRingLayout(memory, g);
    switch (check.verdict)
    {
        case RingLayout::Ok:
        {
#if REREVVED_DEVELOPER
            if (diagnostic)
                *diagnostic = OriginalResidueReadiness::Ok;
#endif
            validatedDevice.store(g, std::memory_order_release);
            REXLOG_INFO("native_ring_stubs: device {:08X} layout checked: B={:08X} S2={:08X} ring_mask={:X} next_fence={:X}",
                        g,
                        memory.Read32(g + kProgressBlock).value_or(0),
                        memory.Read32(g + kScratchBlock).value_or(0),
                        memory.Read32(g + kRingMask).value_or(0),
                        memory.Read32(g + kNextFence).value_or(0));
            return true;
        }
        case RingLayout::NotReady:
#if REREVVED_DEVELOPER
            if (diagnostic)
                *diagnostic = OriginalResidueReadiness::NotReady;
#endif
            NoteRingStub(stub, false, site, std::format("device {:08X} not ready: {}", g, check.detail));
            return false;
        case RingLayout::Mismatch:
#if REREVVED_DEVELOPER
            if (diagnostic)
                *diagnostic = OriginalResidueReadiness::Mismatch;
#endif
            DisableRingStubs(std::format("device {:08X}: {}", g, check.detail));
            NoteRingStub(stub, false, site, "layout mismatch");
            return false;
    }
    return false;
}

template <auto Function>
void callGuest(PPCContext&   ctx,
               std::uint8_t* base,
               std::uint32_t returnAddress,
               std::uint32_t r3,
               std::uint32_t r4 = 0,
               std::uint32_t r5 = 0,
               std::uint32_t r6 = 0,
               std::uint32_t r7 = 0,
               std::uint32_t r8 = 0)
{
    const auto lr = ctx.lr;
    ctx.r3.u64    = r3;
    ctx.r4.u64    = r4;
    ctx.r5.u64    = r5;
    ctx.r6.u64    = r6;
    ctx.r7.u64    = r7;
    ctx.r8.u64    = r8;
    ctx.lr        = returnAddress;
    Function(ctx, base);
    ctx.lr = lr;
}

void kick(std::uint32_t g)
{
    if (const auto services = CurrentRingStubServices())
        services->Kick(guestMemory.Read32(g + kRingWriteIndex).value_or(0));
}

void flushIfPastLimit(PPCContext& ctx, std::uint8_t* base, std::uint32_t g, std::uint32_t returnAddress)
{
    if (CursorPastLimit(guestMemory, g).value_or(false))
        callGuest<sub_8269C588>(ctx, base, returnAddress, g);
}

void recordCoherency(const std::optional<Coherency>& coherency)
{
    if (!coherency)
        return;
    if (coherency->range)
        completion::detail::RecordBarrier(0x8269BB94);
    if (coherency->extra)
        completion::detail::RecordBarrier(0x8269BC54);
}

void consumeFault(std::string_view step, std::uint32_t site) noexcept
{
#if REREVVED_DEVELOPER
    CountRingConsumeFault(step);
#endif
    completion::detail::RecordRingConsumeFault(step, site);
}

// `effects` is set before a stub's first guest effect, so a later exception cannot run Original over
// it; `faulted` is a served call that failed after an effect.
struct StubRun
{
    CensusCause cause   = CensusCause::Refused;
    bool        effects = false;
    bool        faulted = false;
};

bool flush(PPCContext& ctx, std::uint8_t* base, std::uint32_t g, std::uint32_t site, StubRun& run)
{
    run.effects = true;
    recordCoherency(TakeCoherency(guestMemory, g));
    callGuest<sub_8269C400>(ctx, base, 0x8269C61C, g);
    if (const auto fence = CpuFenceSwitch(guestMemory, g))
    {
        callGuest<sub_8269BE70>(ctx, base, 0x8269C660, g, *fence);
        SetCpuFenceMode(guestMemory, g);
    }
    ctx.r3.u64 = guestMemory.Read32(g + kCursor).value_or(0);
    NoteRingStub(RingStub::Flush, true, site);
    return true;
}

bool drain(PPCContext& ctx, std::uint8_t* base, std::uint32_t g, std::uint32_t site, StubRun& run)
{
    if (!guestMemory.Read32(g + kNextFence))
    {
        NoteRingStub(RingStub::Drain, false, site, "next fence unreadable");
        return false;
    }
    run.effects = true;
    flushIfPastLimit(ctx, base, g, 0x8269C838);
    const auto fence = guestMemory.Read32(g + kNextFence);
    if (!fence)
    {
        consumeFault("drain_next_fence", site);
        run.faulted = true;
        NoteRingStub(RingStub::Drain, true, site);
        return true;
    }
    callGuest<sub_8269BE70>(ctx, base, 0x8269C868, g, *fence, 4);
    {
#if REREVVED_DEVELOPER
        const RingWaitScope drainWait(RingWaitKind::Drain, g, site);
#endif
        while (guestMemory.Read32(g + kWorkerPending).value_or(0) != 0)
            std::this_thread::yield();
    }
    NoteRingStub(RingStub::Drain, true, site);
    return true;
}

bool publisher(std::uint32_t g, std::uint32_t site)
{
    switch (ClassifyPublisher(guestMemory, g))
    {
        case PublisherPath::Kick:
            kick(g);
            break;
        case PublisherPath::Silent:
            break;
        case PublisherPath::Original:
            NoteRingStub(RingStub::Publisher, false, site, "G+0x541C or G+0x5B0C set");
            return false;
    }
    NoteRingStub(RingStub::Publisher, true, site);
    return true;
}

bool fence(PPCContext& ctx, std::uint32_t g, std::uint32_t site, StubRun& run)
{
    bool stored = false;
    if (!ApplyFenceFields(guestMemory, g, &stored))
    {
        if (!stored)
        {
            NoteRingStub(RingStub::Fence, false, site, "device fields unreadable");
            return false;
        }
        consumeFault("fence_store", site);
        run.faulted = true;
    }
    // Past the 10 dwords INVALIDATE_STATE and two EVENT_WRITE_SHD would take.
    ctx.r3.u64 = ctx.r4.u32 + 40;
    NoteRingStub(RingStub::Fence, true, site);
    return true;
}

bool callback(PPCContext& ctx, std::uint32_t g, std::uint32_t site)
{
    const auto cursor = CallbackCursor(guestMemory, g, ctx.r4.u32, ctx.r5.u32);
    if (!cursor)
    {
        NoteRingStub(RingStub::Callback, false, site, std::format("{:08X}: emitter state unreadable", ctx.r6.u32));
        return false;
    }
    ctx.r3.u64 = *cursor;
    NoteRingStub(RingStub::Callback, true, site);
    return true;
}

// 0x826A4150 without its packets. 0x826A9C30 is inert outside timestamp mode
// 2, which PlanPreSwap refuses; 0x8269CD20 retains its two dwords.
bool preSwap(PPCContext& ctx, std::uint8_t* base, std::uint32_t g, std::uint32_t site, StubRun& run)
{
    const std::uint32_t flip = ctx.r4.u32;
    std::string         refusal;
    const auto          plan = PlanPreSwap(guestMemory, g, flip, &refusal);
    if (!plan)
    {
        NoteRingStub(RingStub::PreSwap, false, site, refusal);
        return false;
    }
    run.effects = true;
    {
        SetPredicationPreSwapScope setPredication(ctx, g);
        callGuest<sub_8269CD20>(ctx, base, 0x826A4178, g, 0);
    }
    if (flip == 0)
    {
        flushIfPastLimit(ctx, base, g, 0x826A419C);
        completion::detail::RecordPresentFlip(g, true);
    }
    {
        PPCRegister interval{}, device{};
        interval.u64 = plan->interval;
        device.u64   = g;
        ObserveDecodedSwapInterval(interval, device);
    }
    flushIfPastLimit(ctx, base, g, 0x826A4280);
    static std::atomic<bool> logged{ false };
    if (!logged.exchange(true, std::memory_order_relaxed))
        REXLOG_INFO("native_ring_stubs: first flip parameter {:#x}: interval code {} title late threshold {}%", plan->parameter, plan->interval, plan->parameter & 0x7F);
    const auto parameter = LateFlipWithoutWait(plan->parameter);
    callGuest<sub_8269BF40>(ctx, base, 0x826A429C, g, guestMemory.Read32(g + kCursor).value_or(0), 0, kFlipCallback, parameter);
    guestMemory.Write32(g + kCursor, ctx.r3.u32);
    if (flip == 0)
    {
        flushIfPastLimit(ctx, base, g, 0x826A42BC);
        completion::detail::RecordPresentFlip(g, false);
    }
    FinishPreSwap(guestMemory, g);
    NoteRingStub(RingStub::PreSwap, true, site);
    return true;
}

// Keeps 0x826AC218's calls in order, without the coherency packets and submit (its only own
// packets). The ledger releases the fence on the worker's submit at 0x826AB890; skipping it would
// strand the fence or pass it before the worker walks the list.
bool endTiling(PPCContext& ctx, std::uint8_t* base, std::uint32_t g, std::uint32_t site)
{
    const std::uint32_t flags = ctx.r5.u32;
    const auto          high  = guestMemory.Read8(g + kModeHigh);
    if (!high || !guestMemory.Read32(g + kTiling) || !EndTilingCallbackParameter(guestMemory, g) || !EndTilingSubmitsCallback(guestMemory, g))
    {
        NoteRingStub(RingStub::TilingEnd, false, site, "device fields unreadable");
        return false;
    }
    if ((*high & kModeAllocFailed) == 0)
        recordCoherency(SwapCoherency(guestMemory, g));
    callGuest<sub_8269B818>(ctx, base, 0x826AC254, g, kEndTilingCallbackDwords, 32);
    const std::uint32_t callbackBuffer = ctx.r3.u32;
    callGuest<sub_8269B818>(ctx, base, 0x826AC268, g, kEndTilingFenceDwords, 32);
    const std::uint32_t fenceBuffer = ctx.r3.u32;
    callGuest<sub_8269B818>(ctx, base, 0x826AC27C, g, kEndTilingTokenDwords, 4);
    std::uint32_t tokens = ctx.r3.u32;
    const auto    mode   = guestMemory.Read8(g + kModeHigh).value_or(0);
    EndTilingState(guestMemory, g);
    if (mode & kModeAllocFailed)
    {
        callGuest<sub_8269B118>(ctx, base, 0x826AC2A0, g);
        guestMemory.Write8(g + kModeHigh, guestMemory.Read8(g + kModeHigh).value_or(0) & ~kModeAllocFailed);
        ctx.r3.u64 = 1;
        NoteRingStub(RingStub::TilingEnd, true, site);
        return true;
    }
    for (std::size_t i = 0; i < kEndTilingLists.size(); ++i)
        callGuest<sub_8269B508>(ctx, base, 0x826AC2BC + 8 * static_cast<std::uint32_t>(i), g + kEndTilingLists[i]);
    const auto parameter = EndTilingCallbackParameter(guestMemory, g).value_or(0);
    callGuest<sub_8269BF40>(ctx, base, 0x826AC330, g, callbackBuffer - 4, flags | 1, kWorkerKick, parameter);
    const std::uint32_t callbackEnd = ctx.r3.u32 + 4;
    callGuest<sub_8269BCA8>(ctx, base, 0x826AC340, g, fenceBuffer - 4);
    const std::uint32_t fenceEnd = ctx.r3.u32 + 4;
    if (EndTilingSubmitsCallback(guestMemory, g).value_or(true))
    {
        callGuest<sub_8269BD98>(ctx,
                                base,
                                0x826AC3B4,
                                g,
                                tokens,
                                CommandBufferPhysical(callbackBuffer),
                                (callbackEnd - callbackBuffer) / 4,
                                1,
                                g + kPreviousList);
        tokens = ctx.r3.u32;
    }
    callGuest<sub_8269BD98>(ctx, base, 0x826AC3E8, g, tokens, CommandBufferPhysical(fenceBuffer), (fenceEnd - fenceBuffer) / 4, 0, g + kTileList);
    ctx.r3.u64 = 0;
    NoteRingStub(RingStub::TilingEnd, true, site);
    return true;
}

#if REREVVED_DEVELOPER

struct ResidueTrace
{
    bool                  active;
    std::uint64_t         lr;
    OriginalResidueReason reason = OriginalResidueReason::Inactive;

    explicit ResidueTrace(std::uint64_t callerLr) noexcept
    : active(OriginalResidueProbeRequested())
    , lr(active ? callerLr : 0)
    {
    }
};

#else

struct ResidueTrace
{
    static constexpr bool active = false;

    explicit ResidueTrace(std::uint64_t) noexcept
    {
    }
};

#endif

#if REREVVED_DEVELOPER

template <auto Function>
void callGuest64(PPCContext&   ctx,
                 std::uint8_t* base,
                 std::uint32_t returnAddress,
                 std::uint64_t r3,
                 std::uint64_t r4 = 0,
                 std::uint64_t r5 = 0,
                 std::uint64_t r6 = 0,
                 std::uint64_t r7 = 0,
                 std::uint64_t r8 = 0)
{
    const auto lr = ctx.lr;
    ctx.r3.u64    = r3;
    ctx.r4.u64    = r4;
    ctx.r5.u64    = r5;
    ctx.r6.u64    = r6;
    ctx.r7.u64    = r7;
    ctx.r8.u64    = r8;
    ctx.lr        = returnAddress;
    Function(ctx, base);
    ctx.lr = lr;
}

std::atomic<RingConsumeLockFn> lockAcquireCall{ nullptr };
std::atomic<RingConsumeLockFn> lockReleaseCall{ nullptr };

// The kernel spin lock at G+0x2B04, through the guest import. Acquire returns the previous IRQL in r3; release takes it back in r4.
void callSpinLock(bool acquire, PPCContext& ctx, std::uint8_t* base, std::uint64_t lock, std::uint64_t level, std::uint32_t returnAddress)
{
    const auto lr = ctx.lr;
    ctx.r3.u64    = lock;
    ctx.r4.u64    = level;
    ctx.lr        = returnAddress;
    if (const auto call = (acquire ? lockAcquireCall : lockReleaseCall).load(std::memory_order_acquire))
        call(ctx, base);
    else if (acquire)
        __imp__KfAcquireSpinLock(ctx, base);
    else
        __imp__KfReleaseSpinLock(ctx, base);
    ctx.lr = lr;
}

// True while this thread runs the Submit that Publish calls, so the Submit's entry
// check does not repeat the Publish's.
thread_local bool insidePublishConsume = false;

struct PublishNestScope
{
    PublishNestScope() noexcept
    {
        insidePublishConsume = true;
    }

    ~PublishNestScope()
    {
        insidePublishConsume = false;
    }

    PublishNestScope(const PublishNestScope&)            = delete;
    PublishNestScope& operator=(const PublishNestScope&) = delete;
};

std::array<std::atomic<bool>, static_cast<std::size_t>(RingConsumeRefusal::Count)> loggedRefusal{};

void noteRefusal(RingConsumeRefusal refusal, std::uint32_t site, std::string_view function) noexcept
{
    const auto index = static_cast<std::size_t>(refusal);
    if (index >= loggedRefusal.size() || loggedRefusal[index].exchange(true, std::memory_order_relaxed))
        return;
    try
    {
        REXLOG_WARN("native_ring_consume: first {} Original: {} (caller {:08X})", function, kRingConsumeRefusalNames[index], site);
    }
    catch (...)
    {
    }
}

enum class ConsumeOutcome : std::uint8_t
{
    Consumed,
    Faulted,
    Original,
};

void countConsumed(CensusEntry entry, ConsumeOutcome outcome) noexcept
{
    if (outcome == ConsumeOutcome::Faulted)
        CountCensusFault(entry);
    else
        CountCensusConsumed(entry);
}

OriginalResidueDispatch publishDispatch(PublishBranch branch) noexcept
{
    switch (branch)
    {
        case PublishBranch::Starved:
            return OriginalResidueDispatch::ConsumedStarved;
        case PublishBranch::Tiling:
            return OriginalResidueDispatch::ConsumedTiling;
        default:
            return OriginalResidueDispatch::ConsumedSubmit;
    }
}

void notePublishEntryViolation(std::uint32_t g, std::uint32_t site, const PublishConsumePlan& plan) noexcept
{
    static std::atomic<unsigned> examples{ 0 };
    if (examples.fetch_add(1, std::memory_order_relaxed) >= 8)
        return;
    const auto word = [&](std::uint32_t offset)
    {
        return guestMemory.Read32(g + offset).value_or(0);
    };
    const auto hard   = word(kHardLimit);
    const auto buffer = hard >= 4 ? guestMemory.Allocation(hard - 4) : std::nullopt;
    REXLOG_WARN("native_ring_consume: Publish entry from {:08X} branch {} C {:#x} S {:#x} hard {:#x} soft {:#x} tiling {:#x} mode {:#x} buffer {:#x}+{:#x}", site, static_cast<int>(plan.branch), plan.cursor, plan.start, hard, word(kCursorLimit), word(kTiling), word(kModeLow), buffer ? buffer->base : 0, buffer ? buffer->size : 0);
}

// The branch was classified before any effect; from the first mutation on there is no Original and
// a failure counts as a fault. The Publish lease ends before the rollover helper, which can wait.
ConsumeOutcome consumePublish(PPCContext& ctx, std::uint8_t* base, PublishBranch branch, const ResidueTrace& residue, CensusCause& cause)
{
    const auto                   site = static_cast<std::uint32_t>(ctx.lr);
    const std::uint64_t          g64  = ctx.r3.u64;
    const auto                   g    = static_cast<std::uint32_t>(g64);
    std::optional<RingStubLease> lease;
    lease.emplace();
    if (!*lease)
    {
        cause = CensusCause::Lease;
        return ConsumeOutcome::Original;
    }
    PublishConsumePlan plan;
    const auto         refusal = PlanPublishConsume(guestMemory, g, branch, plan);
    if (refusal != RingConsumeRefusal::None)
    {
        cause = CensusCause::Refused;
        CountRingConsumeRefusal(true, refusal);
        if (refusal == RingConsumeRefusal::Recording || refusal == RingConsumeRefusal::Unclassified)
            CountRingConsumeRecording();
        else if (refusal == RingConsumeRefusal::CpuFence)
            CountRingConsumeCpuFence();
        noteRefusal(refusal, site, "Publish");
        return ConsumeOutcome::Original;
    }
    const RingConsumeCall active;
    if (CheckPublishEntry(guestMemory, g, plan) != 0)
        notePublishEntryViolation(g, site, plan);
    if (residue.active)
        NoteOriginalResidueDecision(OriginalResidueFunction::Publish, residue.lr, residue.reason, publishDispatch(plan.branch));

    bool          faulted      = false;
    std::uint64_t branchReturn = plan.next;
    std::uint64_t result       = g64;
    switch (plan.branch)
    {
        case PublishBranch::Submit:
        {
            callGuest64<sub_8269BCA8>(ctx, base, 0x8269C50C, g64, plan.cursor);
            const std::uint64_t submitCursor = ctx.r3.u64 + 4;
            const auto          words        = static_cast<std::int32_t>(static_cast<std::uint32_t>(submitCursor - plan.start)) >> 2;
            {
                const PublishNestScope nested;
                callGuest64<sub_8269BD98>(ctx, base, 0x8269C53C, g64, submitCursor, plan.physical, static_cast<std::uint64_t>(static_cast<std::int64_t>(words)), 0, g64 + kTileList);
            }
            branchReturn = ctx.r3.u64;
            result       = branchReturn;
            break;
        }
        case PublishBranch::Tiling:
        {
            if (plan.count == 0)
                break;
            result            = g64 + kTileList;
            std::uint32_t end = plan.listEnd;
            if (plan.growth)
            {
                callGuest64<sub_8269C170>(ctx, base, 0x8269C4E4, result);
                result = ctx.r3.u64;
                end    = static_cast<std::uint32_t>(result);
            }
            completion::detail::RecordTiledSegment(plan.physical, static_cast<std::uint32_t>(plan.count));
            if (!StoreTilingSegment(guestMemory, g, end, plan.physical, plan.count))
            {
                faulted = true;
                consumeFault("publish_segment_store", site);
            }
            break;
        }
        default:
            break;
    }

    switch (StorePublishTail(guestMemory, g, branchReturn))
    {
        case PublishTail::Stored:
            ctx.r3.u64 = result;
            break;
        case PublishTail::Failed:
            faulted = true;
            consumeFault("publish_tail_store", site);
            ctx.r3.u64 = result;
            break;
        case PublishTail::Rollover:
            lease.reset();
            callGuest64<sub_8269C270>(ctx, base, 0x8269C568, g64, 0);
            break;
    }
    return faulted ? ConsumeOutcome::Faulted : ConsumeOutcome::Consumed;
}

// From the ledger's list on there is no Original; a failed read or store counts as a fault and stops the call.
ConsumeOutcome consumeBeginTiling(PPCContext& ctx, std::uint8_t* base)
{
    const auto          site  = static_cast<std::uint32_t>(ctx.lr);
    const std::uint64_t g64   = ctx.r3.u64;
    const auto          g     = static_cast<std::uint32_t>(g64);
    const auto          fault = [&](std::string_view step)
    {
        consumeFault(step, site);
        ctx.r3.u64 = 0;
        return ConsumeOutcome::Faulted;
    };
    completion::detail::BeginTiledList();
    callGuest64<sub_8269C588>(ctx, base, 0x826AC0C4, g64);
    callGuest64<sub_8269B0E0>(ctx, base, 0x826AC0CC, g64);
    if (!StoreBeginTilingState(guestMemory, g))
        return fault("begin_state_store");
    static constexpr std::array<std::uint32_t, 7> kListReturns{ 0x826AC114, 0x826AC120, 0x826AC12C, 0x826AC138, 0x826AC144, 0x826AC150, 0x826AC15C };
    for (std::size_t i = 0; i < kListReturns.size(); ++i)
        callGuest64<sub_8269C3E0>(ctx, base, kListReturns[i], g64 + kEndTilingLists[i], g64);
    const auto cursor = guestMemory.Read32(g + kListEnd);
    const auto limit  = guestMemory.Read32(g + kListLimit);
    if (!cursor || !limit)
        return fault("begin_list_read");
    std::uint64_t record = *cursor;
    if (static_cast<std::uint32_t>(*cursor + kBeginRecordBytes) > *limit)
    {
        callGuest64<sub_8269C170>(ctx, base, 0x826AC178, g64 + kTileList);
        record = ctx.r3.u64;
    }
    if (!StoreBeginTilingRecord(guestMemory, g, static_cast<std::uint32_t>(record)))
        return fault("begin_record_store");
    ctx.r3.u64 = record;
    return ConsumeOutcome::Consumed;
}

// The handler's guest calls as the guest makes them: the frame is the 160 bytes below the caller's
// r1, each call sees its call-site link register inside 0x826AB740, and a callee observes the
// handler's registers. Only the argument registers the handler sets are set.
class HostWorkerEffects final : public IWorkerTokenEffects
{
public:
    HostWorkerEffects(PPCContext& context, std::uint8_t* membase, std::uint32_t device, std::uint64_t worker, std::uint64_t frameBase) noexcept
    : ctx(context)
    , base(membase)
    , g(device)
    , w(worker)
    , frame(static_cast<std::uint32_t>(frameBase))
    , frame64(frameBase)
    {
    }

    void Dispatch(std::uint32_t word) override
    {
        ObserveTilingHandlerToken(word);
    }

    void Link(std::uint32_t word) override
    {
        ObserveTilingHandlerLink(word);
    }

    // The stack below the frame that a callee's prologue stores reach (176, 8, 112 and 272 bytes);
    // deeper accesses are the guest's own, and a fault there is the one Original takes.
    bool Reachable(WorkerCallee callee) override
    {
        switch (callee)
        {
            case WorkerCallee::Submit:
                if (!guestMemory.WritableRange(frame + 80, 8))
                {
                    failed = frame + 80;
                    return false;
                }
                return stack(176);
            case WorkerCallee::Copy:
                return stack(8);
            case WorkerCallee::Refresh:
                return stack(112);
            case WorkerCallee::Range:
                return stack(272);
        }
        return false;
    }

    std::uint32_t Unreachable() const override
    {
        return failed;
    }

    bool Submit(const WorkerLive& registers, std::uint32_t dwords, std::uint32_t physical) override
    {
        if (!guestMemory.Write32(frame + 80, dwords) || !guestMemory.Write32(frame + 84, physical))
            return false;
        completion::detail::RecordReplaySubmit(physical, dwords, kTokenSubmitSite);
        live(registers);
        ctx.r5.u64 = 1;
        ctx.r4.u64 = frame64 + 80; // addi r4,r1,80 on the full register
        ctx.r3.u64 = g;
        call<sub_8269B900>(kTokenSubmitReturn);
        return true;
    }

    bool CopyRecord(const WorkerLive& registers, std::uint64_t destination, std::uint64_t source, std::uint32_t bytes) override
    {
        live(registers);
        ctx.r4.u64 = source;
        ctx.r3.u64 = destination;
        ctx.r5.u64 = bytes;
        call<sub_827F8550>(kTokenCopyReturn);
        return true;
    }

    bool Refresh(const WorkerLive& registers) override
    {
        live(registers);
        ctx.r3.u64 = w;
        call<sub_826AB360>(kTokenRefreshReturn);
        return true;
    }

    bool NoteRange(const WorkerLive& registers, std::uint64_t record, std::uint32_t first, std::uint32_t second) override
    {
        live(registers);
        ctx.r3.u64 = record;
        ctx.r5.u64 = std::uint64_t{ second };
        ctx.r4.u64 = std::uint64_t{ first };
        call<sub_826AB160>(kTokenRangeReturn);
        return true;
    }

private:
    std::uint32_t failed = 0;

    bool stack(std::uint32_t extent)
    {
        if (guestMemory.WritableRange(frame - extent, extent))
            return true;
        failed = frame - extent;
        return false;
    }

    void live(const WorkerLive& registers) noexcept
    {
        ctx.r26.u64 = 0xFFFFFFFF87000000ULL; // lis r26,-30976
        ctx.r27.u64 = g;
        ctx.r30.u64 = w;
        ctx.r31.u64 = registers.r31;
        ctx.r9.u64  = registers.r9;
        ctx.r10.u64 = registers.r10;
        ctx.r11.u64 = registers.r11;
    }

    template <auto Function>
    void call(std::uint32_t returnAddress)
    {
        const auto lr = ctx.lr;
        ctx.lr        = returnAddress;
        Function(ctx, base);
        ctx.lr = lr;
    }

    PPCContext&   ctx;
    std::uint8_t* base;
    std::uint32_t g;
    std::uint64_t w;
    std::uint32_t frame;
    std::uint64_t frame64;
};

std::array<std::atomic<bool>, kCensusCauseCount> loggedTokenHandoff{};

struct TokenHandoff
{
    std::uint64_t cursor  = 0;
    std::uint64_t worker  = 0;
    std::uint64_t r1      = 0;
    std::uint32_t site    = 0;
    std::uint32_t word    = 0;
    std::uint32_t address = 0;
    bool          prescan = false;
};

void logTokenHandoff(CensusCause cause, WorkerRefusal refusal, const TokenHandoff& at) noexcept
{
    const auto slot = static_cast<std::size_t>(cause);
    if (loggedTokenHandoff[slot].exchange(true, std::memory_order_relaxed))
        return;
    try
    {
        REXLOG_INFO("native_consume_token_handler: first Original handoff for cause {}: {} at word {:08X} cursor {:016X} worker {:016X} r1 {:016X} inaccessible {:08X} (caller {:08X}, {})",
                    CensusCauseName(cause),
                    kWorkerRefusalNames[static_cast<std::size_t>(refusal)],
                    at.word,
                    at.cursor,
                    at.worker,
                    at.r1,
                    at.address,
                    at.site,
                    at.prescan ? "whole call" : "mid-list");
    }
    catch (...)
    {
    }
}

CensusCause refusalCause(WorkerRefusal refusal) noexcept
{
    switch (refusal)
    {
        case WorkerRefusal::Unreadable:
            return CensusCause::Unreadable;
        case WorkerRefusal::Bound:
            return CensusCause::Bound;
        case WorkerRefusal::Alias:
            return CensusCause::Alias;
        case WorkerRefusal::Stack:
            return CensusCause::Stack;
        default:
            return CensusCause::Token;
    }
}

constexpr std::uint32_t kTokenPrescanSteps = 1U << 18;

constexpr std::uint32_t kTokenStackBelowFrame = 1024;

// Register forms the host reproduces: a zero high half or a 32-bit sign extension. The generated
// guest updates r1 through its low word only, so r1 keeps its high half.
constexpr bool guestRegisterForm(std::uint64_t value) noexcept
{
    const auto high = static_cast<std::uint32_t>(value >> 32);
    return high == 0 || (high == 0xFFFFFFFFU && (value & 0x80000000U) != 0);
}

// A read-only prescan runs first: anything unmodelled or inaccessible hands the whole call to
// Original, untouched. The walk then runs on live memory; a live word that is not a taken token, or a
// failed preflight, ends it and Original takes the list from that cursor. Original then differs in
// r4 and r12, which no callee reads before setting.
ConsumeOutcome consumeTokenHandler(PPCContext& ctx, std::uint8_t* base, CensusCause& cause)
{
    const auto          site    = static_cast<std::uint32_t>(ctx.lr);
    const std::uint64_t entryR1 = ctx.r1.u64, entryR3 = ctx.r3.u64, entryR4 = ctx.r4.u64, entryR12 = ctx.r12.u64, entryLr = ctx.lr;
    const auto          entrySp = static_cast<std::uint32_t>(entryR1);
    TokenHandoff        handoff{ entryR3, entryR4, entryR1, site, 0, 0, true };
    if (!guestRegisterForm(entryR1) || !guestRegisterForm(entryR3) || !guestRegisterForm(entryR4))
    {
        cause = CensusCause::Registers;
        logTokenHandoff(cause, WorkerRefusal::None, handoff);
        return ConsumeOutcome::Original;
    }
    const auto global = guestMemory.Read32(kDeviceGlobal);
    const auto device = global ? guestMemory.Read32(*global) : std::nullopt;
    if (!device)
    {
        cause = CensusCause::Device;
        logTokenHandoff(cause, WorkerRefusal::None, handoff);
        return ConsumeOutcome::Original;
    }
    const std::uint32_t frame   = entrySp - 160;
    const std::uint64_t frame64 = (entryR1 & 0xFFFFFFFF00000000ULL) | frame;
    // All of [frame, entrySp) must be one writable heap range, or the saves could succeed up to a heap boundary and fail after the first.
    if (!guestMemory.WritableRange(frame, 160))
    {
        cause = CensusCause::Frame;
        logTokenHandoff(cause, WorkerRefusal::None, handoff);
        return ConsumeOutcome::Original;
    }

    // The ring is the allocation holding the hard limit's last dword (G+0x34), so ring writes, wrap
    // included, stay in it. The ring and the device block must be clear of the stack.
    const auto hard = guestMemory.Read32(*device + ring_layout::kHardLimit);
    const auto ring = hard && *hard >= 4 ? guestMemory.Allocation(*hard - 4) : std::nullopt;
    if (!ring)
    {
        cause = CensusCause::Device;
        logTokenHandoff(cause, WorkerRefusal::None, handoff);
        return ConsumeOutcome::Original;
    }
    WorkerRegions regions;
    regions.deviceLow   = *device;
    regions.deviceBytes = ring_layout::kDeviceEnd;
    regions.ringLow     = ring->base;
    regions.ringBytes   = ring->size;

    HostWorkerEffects effects(ctx, base, *device, entryR4, frame64);
    try
    {
        const auto scan = PrescanWorkerTokens(walkMemory, effects, entryR4, entryR3, kTokenPrescanSteps, nullptr, frame - kTokenStackBelowFrame, kTokenStackBelowFrame + 160, regions);
        if (scan.end != WorkerWalkEnd::Returned)
        {
            cause           = refusalCause(scan.refusal);
            handoff.cursor  = scan.cursor;
            handoff.word    = scan.word;
            handoff.address = scan.address;
            logTokenHandoff(cause, scan.refusal, handoff);
            return ConsumeOutcome::Original;
        }
    }
    catch (...)
    {
        cause = CensusCause::Allocation;
        logTokenHandoff(cause, WorkerRefusal::None, handoff);
        return ConsumeOutcome::Original;
    }

    const std::array<std::uint64_t, 7> saved{ ctx.r25.u64, ctx.r26.u64, ctx.r27.u64, ctx.r28.u64, ctx.r29.u64, ctx.r30.u64, ctx.r31.u64 };
    for (std::uint32_t k = 0; k < 7; ++k)
        if (!guestMemory.Write64(entrySp - 64 + 8 * k, saved[k]))
        {
            cause = CensusCause::Frame;
            return ConsumeOutcome::Original;
        }
    if (!guestMemory.Write32(entrySp - 8, static_cast<std::uint32_t>(entryLr)) || !guestMemory.Write32(frame, entrySp))
    {
        cause = CensusCause::Frame;
        return ConsumeOutcome::Original;
    }

    ctx.r1.u64  = frame64;
    ctx.r12.u64 = entryLr;
    WorkerWalkOptions live;
    live.stackLow   = frame - kTokenStackBelowFrame;
    live.stackBytes = kTokenStackBelowFrame + 160;
    live.regions    = regions;
    const auto walk = WalkWorkerTokens(walkMemory, effects, entryR4, entryR3, live);
    ctx.r1.u64      = entryR1;
    ctx.lr          = entryLr;
    ctx.r25.u64     = saved[0];
    ctx.r26.u64     = saved[1];
    ctx.r27.u64     = saved[2];
    ctx.r28.u64     = saved[3];
    ctx.r29.u64     = saved[4];
    ctx.r30.u64     = saved[5];
    ctx.r31.u64     = saved[6];
    ctx.r3.u64      = walk.cursor;
    if (walk.end == WorkerWalkEnd::Returned)
    {
        ctx.r12.u64 = static_cast<std::uint32_t>(entryLr);
        return ConsumeOutcome::Consumed;
    }
    if (walk.end == WorkerWalkEnd::Faulted)
    {
        consumeFault("token_handler", site);
        return ConsumeOutcome::Faulted;
    }
    ctx.r4.u64      = entryR4;
    ctx.r12.u64     = entryR12;
    cause           = CensusCause::Diverged;
    handoff.cursor  = walk.cursor;
    handoff.word    = walk.word;
    handoff.address = walk.address;
    handoff.prescan = false;
    logTokenHandoff(cause, walk.refusal, handoff);
    return ConsumeOutcome::Original;
}

ConsumeOutcome consumeSubmit(PPCContext& ctx, std::uint8_t* base, const CompletionScope& completionProbe, ResidueTrace& residue, CensusCause& cause)
{
    const auto          site     = static_cast<std::uint32_t>(ctx.lr);
    const std::uint64_t g64      = ctx.r3.u64;
    const std::uint64_t token    = ctx.r4.u64;
    const std::uint64_t physical = ctx.r5.u64;
    const std::uint64_t dwords   = ctx.r6.u64;
    const std::uint64_t add      = ctx.r7.u64;
    const std::uint64_t list     = ctx.r8.u64;
    const auto          g        = static_cast<std::uint32_t>(g64);
    const RingStubLease lease;
    if (!lease)
    {
        cause          = CensusCause::Lease;
        residue.reason = OriginalResidueReason::Inactive;
        NoteRingStub(RingStub::Submit, false, site, "services withdrawn");
        return ConsumeOutcome::Original;
    }
    PublisherDiagnostic publisher;
    RaiseDiagnostic     raise;
    const auto          path = ClassifyPublisher(guestMemory, g, &publisher);
    cause                    = CensusCause::Refused;
    if (path == PublisherPath::Original)
    {
        residue.reason = OriginalResidueSubmitReason(publisher, raise, false);
        NoteRingStub(RingStub::Submit, false, site, "G+0x541C or G+0x5B0C set");
        return ConsumeOutcome::Original;
    }
    const auto entry = guestMemory.Read32(g + kWorkerPending);
    if (!entry)
    {
        CountRingConsumeRefusal(false, RingConsumeRefusal::PendingUnreadable);
        residue.reason = OriginalResidueReason::PendingUnreadable;
        NoteRingStub(RingStub::Submit, false, site, "pending N unreadable");
        return ConsumeOutcome::Original;
    }
    const auto refusal = PlanSubmitConsume(guestMemory, g, static_cast<std::uint32_t>(token), static_cast<std::uint32_t>(list), *entry);
    if (refusal != RingConsumeRefusal::None)
    {
        CountRingConsumeRefusal(false, refusal);
        residue.reason = SubmitRefusalResidueReason(refusal);
        noteRefusal(refusal, site, "Submit");
        NoteRingStub(RingStub::Submit, false, site, kRingConsumeRefusalNames[static_cast<std::size_t>(refusal)]);
        return ConsumeOutcome::Original;
    }

    const RingConsumeCall active;
    if (!insidePublishConsume)
        CheckSubmitEntry(guestMemory, g);
    const auto    physicalWord = static_cast<std::uint32_t>(physical);
    const auto    dwordsWord   = static_cast<std::uint32_t>(dwords);
    const auto    addWord      = static_cast<std::uint32_t>(add);
    std::uint64_t locked       = 0;
    bool          faulted      = false;
    if (*entry != 0)
    {
        callSpinLock(true, ctx, base, g64 + kSubmitLock, 0, 0x8269BDD8);
        locked           = ctx.r3.u64;
        const auto again = guestMemory.Read32(g + kWorkerPending);
        if (!again || *again != 0)
        {
            if (residue.active)
                NoteOriginalResidueDecision(OriginalResidueFunction::Submit, residue.lr, OriginalResidueReason::PendingNonzero, OriginalResidueDispatch::ConsumedDeferred);
            completionProbe.Stubbed();
            if (!again)
            {
                faulted = true;
                consumeFault("submit_locked_pending_read", site);
            }
            else
            {
                NoteTilingSubmitArm(TilingArm::Deferred);
                completion::detail::RecordDeferredKick(physicalWord, dwordsWord);
                // A node without its terminator must never become reachable, so a failed token store ends before the link.
                if (!StoreDeferredToken(guestMemory, static_cast<std::uint32_t>(token), physicalWord, dwordsWord))
                {
                    faulted = true;
                    consumeFault("submit_token_store", site);
                }
                else
                {
                    callGuest64<sub_8269B550>(ctx, base, 0x8269BE10, list, token, token + 0x10);
                    ObserveCompletionStoreBegin(0x8269BE1C);
                    if (const auto stored = StorePendingAdd(guestMemory, g, addWord))
                        ObserveCompletionStoreEnd(0x8269BE1C, g, CompletionThread(), CompletionAdd::Deferred, addWord, *stored);
                    else
                    {
                        faulted = true;
                        consumeFault("submit_pending_store", site);
                    }
                }
            }
            callSpinLock(false, ctx, base, g64 + kSubmitLock, locked, 0x8269BE2C);
            ctx.r3.u64 = token + 0x10;
            NoteRingStub(RingStub::Submit, true, site);
            return faulted ? ConsumeOutcome::Faulted : ConsumeOutcome::Consumed;
        }
        callSpinLock(false, ctx, base, g64 + kSubmitLock, locked, 0x8269BE2C);
    }

    if (residue.active)
        NoteOriginalResidueDecision(OriginalResidueFunction::Submit,
                                    residue.lr,
                                    path == PublisherPath::Kick ? OriginalResidueReason::ServedKick : OriginalResidueReason::ServedSilent,
                                    path == PublisherPath::Kick ? OriginalResidueDispatch::ServedKick : OriginalResidueDispatch::ServedSilent);
    completionProbe.Stubbed();
    ObserveCompletionStubBegin();
    const auto stored = StorePendingAdd(guestMemory, g, addWord);
    ObserveCompletionStubEnd(g, CompletionThread(), addWord, stored.has_value());
    if (!stored)
    {
        faulted = true;
        consumeFault("submit_pending_store", site);
    }
    NoteTilingSubmitArm(TilingArm::Direct);
    completion::detail::RecordDirectSubmit(physicalWord, dwordsWord);
    if (path == PublisherPath::Kick)
        kick(g);
    else
        completion::detail::RecordSilentSubmit(); // host-only: no kick, index or RPTR effect
    ctx.r3.u64 = token;
    NoteRingStub(RingStub::Submit, true, site);
    return faulted ? ConsumeOutcome::Faulted : ConsumeOutcome::Consumed;
}

#endif

#if REREVVED_DEVELOPER

std::atomic<RingConsumeLockFn> workerKickEventCall{ nullptr };
std::atomic<WorkerKickStoreFn> workerKickStoreHook{ nullptr };

// native_consume_worker_kick: 0x826AC020 on the host, in the guest's order; it has no branch.
// Everything that can refuse is read before the first store, and the stack frame must not share
// backing with a word the body reads or stores. Registers end as the guest leaves them.
bool consumeWorkerKick(PPCContext& ctx, std::uint8_t* base, StubRun& run)
{
    run.cause = CensusCause::Off;
    if (!TokenHandlerConsumeCvar())
        return false;
    run.cause                = CensusCause::Device;
    const std::uint32_t pcr  = ctx.r13.u32;
    const auto          cpu  = walkMemory.Read8(pcr + kThreadCpuIndex);
    const auto          cell = walkMemory.Read32(kDeviceGlobal);
    if (!cpu || !cell || !*cell)
        return false;
    const auto device = walkMemory.Read32(*cell);
    if (!device || !*device)
        return false;
    const std::uint32_t g     = *device;
    const std::uint32_t queue = g + kWorkerQueueBase + kWorkerQueueStride * *cpu;
    if (validatedDevice.load(std::memory_order_acquire) != g)
    {
        run.cause = CensusCause::Inactive;
        return false;
    }
    const std::uint32_t frame = ctx.r1.u32 - 96;
    if (!guestMemory.WritableRange(frame, 96))
    {
        run.cause = CensusCause::Frame;
        return false;
    }
    constexpr std::uint32_t kQueueSpan = kWorkerQueueSlots + 16 - kWorkerQueuePushed;
    if (!guestMemory.WritableRange(queue + kWorkerQueuePushed, kQueueSpan))
    {
        run.cause = CensusCause::Unreadable;
        return false;
    }
    const auto stackKey = GuestSpanKey(frame, 96);
    const auto cpuKey   = GuestSpanKey(pcr + kThreadCpuIndex, 1);
    const auto cellKey  = GuestSpanKey(kDeviceGlobal, 4);
    const auto ptrKey   = GuestSpanKey(*cell, 4);
    const auto queueKey = GuestSpanKey(queue + kWorkerQueuePushed, kQueueSpan);
    if (!stackKey || !cpuKey || !cellKey || !ptrKey || !queueKey || GuestKeysOverlap(*stackKey, 96, *cpuKey, 1) || GuestKeysOverlap(*stackKey, 96, *cellKey, 4) ||
        GuestKeysOverlap(*stackKey, 96, *ptrKey, 4) || GuestKeysOverlap(*stackKey, 96, *queueKey, kQueueSpan))
    {
        run.cause = CensusCause::Alias;
        return false;
    }
    const auto pushed = walkMemory.Read32(queue + kWorkerQueuePushed);
    if (!pushed)
    {
        run.cause = CensusCause::Unreadable;
        return false;
    }

    run.effects     = true;
    const auto load = [&](std::uint32_t address)
    {
        const auto value = walkMemory.Read32(address);
        if (!value)
            throw std::runtime_error(std::format("worker kick: unreadable word {:08X}", address));
        return *value;
    };
    const auto store = [&](std::uint32_t address, std::uint32_t value)
    {
        if (!guestMemory.Write32(address, value))
            throw std::runtime_error(std::format("worker kick: unwritable word {:08X}", address));
        if (const auto hook = workerKickStoreHook.load(std::memory_order_relaxed))
            hook(address);
    };

    ctx.r12.u64 = ctx.lr;
    store(ctx.r1.u32 + static_cast<std::uint32_t>(-8), ctx.r12.u32);
    if (!guestMemory.Write64(ctx.r1.u32 + static_cast<std::uint32_t>(-16), ctx.r31.u64))
        throw std::runtime_error("worker kick: unwritable frame");
    if (const auto hook = workerKickStoreHook.load(std::memory_order_relaxed))
        hook(ctx.r1.u32 + static_cast<std::uint32_t>(-16));
    const std::uint32_t ea = static_cast<std::uint32_t>(-96) + ctx.r1.u32;
    store(ea, ctx.r1.u32);
    ctx.r1.u32  = ea;
    ctx.r10.u64 = *cpu;
    ctx.r5.u64  = ctx.r3.u64;
    ctx.r10.s64 = static_cast<std::int64_t>(ctx.r10.u64 * static_cast<std::uint64_t>(80));
    ctx.r11.u64 = g;
    ctx.r3.s64  = -1431699456;
    ctx.r11.u64 = ctx.r10.u64 + ctx.r11.u64;
    ctx.r3.u64  = ctx.r3.u64 | 43690;
    ctx.r31.s64 = ctx.r11.s64 + 11324;
    ctx.r10.u64 = *pushed;
    ctx.r10.u64 = ctx.r10.u32 & 0x3;
    ctx.r10.s64 = ctx.r10.s64 + 16;
    ctx.r10.u64 = std::rotl(ctx.r10.u32 | (ctx.r10.u64 << 32), 2) & 0xFFFFFFFC;
    ObserveTilingRootDelivered(ctx.r31.u32, ctx.r5.u32);
    store(ctx.r10.u32 + ctx.r31.u32, ctx.r5.u32);
    ctx.r10.u64 = load(ctx.r11.u32 + 11380);
    ctx.r10.s64 = ctx.r10.s64 + 1;
    store(ctx.r11.u32 + 11380, ctx.r10.u32);
    ctx.lr = 0x826AC07C;
    sub_826AAEC0(ctx, base);
    ctx.r3.u64 = ctx.r5.u64;
    ctx.lr     = 0x826AC084;
    sub_826AAEC0(ctx, base);
    ctx.r5.s64 = 0;
    ctx.r4.s64 = 1;
    ctx.r3.s64 = ctx.r31.s64 + 32;
    ctx.lr     = 0x826AC094;
    if (const auto call = workerKickEventCall.load(std::memory_order_acquire))
        call(ctx, base);
    else
        __imp__KeSetEvent(ctx, base);
    ctx.r1.s64       = ctx.r1.s64 + 96;
    ctx.r12.u64      = load(ctx.r1.u32 + static_cast<std::uint32_t>(-8));
    ctx.lr           = ctx.r12.u64;
    const auto saved = walkMemory.Read32(ctx.r1.u32 + static_cast<std::uint32_t>(-16));
    const auto low   = walkMemory.Read32(ctx.r1.u32 + static_cast<std::uint32_t>(-12));
    if (!saved || !low)
        throw std::runtime_error("worker kick: unreadable frame");
    ctx.r31.u64 = (std::uint64_t{ *saved } << 32) | *low;
    return true;
}

#endif

RingStub stubFor(std::uint32_t address)
{
    switch (address)
    {
        case 0x8269C588:
            return RingStub::Flush;
        case 0x8269C810:
            return RingStub::Drain;
        case 0x8269B900:
            return RingStub::Publisher;
        case 0x8269B2A0:
            return RingStub::DirectWriter;
        case 0x8269B1F0:
            return RingStub::RingWait;
        case 0x8269BCA8:
            return RingStub::Fence;
        case 0x8269BF40:
            return RingStub::Callback;
        case 0x826A4150:
            return RingStub::PreSwap;
        default:
            return RingStub::TilingCallbacks;
    }
}

bool serveRingStub(std::uint32_t address, PPCContext& ctx, std::uint8_t* base, StubRun& run)
{
    const auto site = static_cast<std::uint32_t>(ctx.lr);
    const auto stub = stubFor(address);
    if (address == kWorkerKick)
    {
        // Delivered by the interrupt callback; it always runs as guest code.
        NoteRingStub(RingStub::TilingCallbacks, validatedDevice.load(std::memory_order_acquire) != 0, site, "before a device was checked");
        run.cause = CensusCause::NoConsume;
#if REREVVED_DEVELOPER
        if (WorkerKickConsumeRequested()) [[unlikely]]
            return consumeWorkerKick(ctx, base, run);
#endif
        return false;
    }
    const std::uint32_t g = ctx.r3.u32;
    if (!ready(g, stub, site))
    {
        run.cause = CensusCause::Inactive;
        return false;
    }
    switch (address)
    {
        case 0x8269C588:
            return flush(ctx, base, g, site, run);
        case 0x8269C810:
            return drain(ctx, base, g, site, run);
        case 0x8269B900:
            return publisher(g, site);
        case 0x8269B2A0:
            if (!DirectWriterIsStubbed(guestMemory, g, site))
            {
                NoteRingStub(RingStub::DirectWriter, false, site, site == kRingInitWriterReturn ? "ring initialization" : "G+0x541C or G+0x5B0C set");
                return false;
            }
            NoteRingStub(RingStub::DirectWriter, true, site);
            return true;
        case 0x8269B1F0:
        {
            const auto position = RingSpaceWait(guestMemory, g, ctx.r4.u32, ctx.r5.u32);
            if (!position)
            {
                NoteRingStub(RingStub::RingWait, false, site, "ring mask unreadable");
                return false;
            }
            ctx.r3.u64 = *position;
            NoteRingStub(RingStub::RingWait, true, site);
            return true;
        }
        case 0x8269BCA8:
            return fence(ctx, g, site, run);
        case 0x8269BF40:
            return callback(ctx, g, site);
        case 0x826A4150:
            return preSwap(ctx, base, g, site, run);
        default:
            return false;
    }
}

bool runRingStub(std::uint32_t address, PPCContext& ctx, std::uint8_t* base) noexcept
{
    const auto entry = RoutedCensusEntry(address);
    StubRun    run;
    try
    {
        if (serveRingStub(address, ctx, base, run))
        {
            if (run.faulted)
                CountCensusFault(entry);
            else
                CountCensusConsumed(entry);
            return true;
        }
    }
    catch (...)
    {
        // Bookkeeping never unwinds into guest code, and Original never runs over an effect.
        if (run.effects)
            FailStopAfterEffect(entry, address);
        run.cause = CensusCause::Exception;
    }
    CountCensusOriginal(entry, run.cause);
    return false;
}

[[maybe_unused]] const bool runnerRegistered = (RegisterRingStubRunner(&runRingStub), true);

} // namespace

IRingStubMemory* GuestRingMemory() noexcept
{
    return rex::system::kernel_state() ? &guestMemory : nullptr;
}

#if REREVVED_DEVELOPER
void SetRingConsumeLockCallsForTesting(RingConsumeLockFn acquire, RingConsumeLockFn release) noexcept
{
    lockAcquireCall.store(acquire, std::memory_order_release);
    lockReleaseCall.store(release, std::memory_order_release);
}

void SetWorkerKickEventCallForTesting(RingConsumeLockFn call) noexcept
{
    workerKickEventCall.store(call, std::memory_order_release);
}

void SetWorkerKickStoreHookForTesting(WorkerKickStoreFn hook) noexcept
{
    workerKickStoreHook.store(hook, std::memory_order_release);
}
#endif

bool RingStubOriginalLoggedForTesting(RingStub stub) noexcept
{
    return loggedOriginal[static_cast<std::size_t>(stub)].load(std::memory_order_relaxed);
}

void ResetRingStubLogsForTesting() noexcept
{
    for (std::size_t i = 0; i < kRingStubCount; ++i)
    {
        loggedStubbed[i].store(false, std::memory_order_relaxed);
        loggedOriginal[i].store(false, std::memory_order_relaxed);
    }
}

bool CheckRingStubReadinessForTesting(IRingStubMemory& memory, std::uint32_t g, RingStub stub, std::uint32_t site, OriginalResidueReadiness* diagnostic)
{
    return ready(g, stub, site, diagnostic, memory);
}

void NoteRingStub(RingStub stub, bool stubbed, std::uint32_t site, std::string_view detail) noexcept
{
    CountRingStub(stub, stubbed);
    auto& logged = stubbed ? loggedStubbed : loggedOriginal;
    if (logged[static_cast<std::size_t>(stub)].exchange(true, std::memory_order_relaxed))
        return;
    try
    {
        if (stubbed)
            REXLOG_INFO("native_ring_stubs: first {} call (caller {:08X})", FieldName(stub), site);
        else
            REXLOG_WARN("native_ring_stubs: first {}_original call (caller {:08X}){}{}", FieldName(stub), site, detail.empty() ? "" : ": ", detail);
    }
    catch (...)
    {
    }
}

} // namespace rerevved::gpu::guest_d3d

namespace guest = rerevved::gpu::guest_d3d;

// Runs Original; only developer builds with native_ring_consume_publish replace it. Tiled segments store {0x81000000 | dwords, physical} for replay.
REX_HOOK_RAW(sub_8269C400)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
    guest::CountCensusEnter(guest::CensusEntry::Publish);
    auto                cause = guest::CensusCause::Inactive;
    guest::ResidueTrace residue(ctx.lr);
#if REREVVED_DEVELOPER
    bool       ptReady         = false;
    auto       ptBranch        = guest::PublishBranch::Unreadable;
    const bool consumeEligible = guest::RingConsumePublishRequested() && rerevved::gpu::completion::guestProgressActive.load(std::memory_order_relaxed);
    if (residue.active && guest::RingConsumePublishRequested())
        guest::MarkOriginalResidueRingConsume();
#endif
    if (guest::ringStubsActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        const auto site = static_cast<std::uint32_t>(ctx.lr);
#if REREVVED_DEVELOPER
        guest::OriginalResidueReadiness readiness{};
        const auto                      readinessOut = residue.active ? &readiness : nullptr;
#else
        guest::OriginalResidueReadiness* const readinessOut = nullptr;
#endif
        if (guest::ready(ctx.r3.u32, guest::RingStub::Publish, site, readinessOut))
        {
            cause = guest::CensusCause::Off;
            guest::PublishDiagnostic diagnostic;
            const auto               branch = guest::ClassifyPublish(guest::guestMemory, ctx.r3.u32, residue.active ? &diagnostic : nullptr);
#if REREVVED_DEVELOPER
            ptReady  = true;
            ptBranch = branch;
            if (residue.active)
                residue.reason = guest::OriginalResiduePublishReason(diagnostic.branch);
#endif
            switch (branch)
            {
                case guest::PublishBranch::Submit:
                case guest::PublishBranch::Starved:
                    guest::NoteRingStub(guest::RingStub::Publish, true, site);
                    break;
                case guest::PublishBranch::Recording:
                    guest::NoteRingStub(guest::RingStub::Publish, false, site, "recording branch");
                    break;
                case guest::PublishBranch::Tiling:
#if REREVVED_DEVELOPER
                    if (consumeEligible)
                    {
                        guest::CountRingStub(guest::RingStub::Publish, false);
                        break;
                    }
#endif
                    guest::NoteRingStub(guest::RingStub::Publish, false, site, "tiled segment branch");
                    break;
                case guest::PublishBranch::Unreadable:
                    guest::NoteRingStub(guest::RingStub::Publish, false, site, "device fields unreadable");
                    break;
            }
        }
#if REREVVED_DEVELOPER
        else if (residue.active)
            residue.reason = guest::OriginalResidueReadyReason(readiness);
#endif
    }
#if REREVVED_DEVELOPER
    const bool consumeMode = ptReady && consumeEligible;
    if (consumeMode)
    {
        const auto outcome = guest::consumePublish(ctx, base, ptBranch, residue, cause);
        if (outcome != guest::ConsumeOutcome::Original)
        {
            guest::countConsumed(guest::CensusEntry::Publish, outcome);
            return;
        }
    }
#endif
    guest::CountCensusOriginal(guest::CensusEntry::Publish, cause);
#if REREVVED_DEVELOPER
    if (residue.active)
        guest::NoteOriginalResidueDecision(guest::OriginalResidueFunction::Publish,
                                           residue.lr,
                                           residue.reason,
                                           consumeMode ? guest::OriginalResidueDispatch::Original : guest::OriginalResidueDispatch::Classified);
#endif
    __imp__sub_8269C400(ctx, base);
}

REX_HOOK_RAW(sub_8269BD98)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
    guest::CountCensusEnter(guest::CensusEntry::Submit);
    auto                           cause = guest::CensusCause::Inactive;
    guest::ResidueTrace            residue(ctx.lr);
    const guest::CompletionScope   completionProbe(0x8269BD98, ctx);
    const guest::TilingSubmitScope tilingProbe(ctx.r3.u32, ctx.lr, ctx.r7.u32);

    const guest::TilingEndCallScope tilingEndCall(ctx);
#if REREVVED_DEVELOPER
    // Requested without its ledger is not the legacy body: that call runs Original.
    const bool requested   = guest::RingConsumePublishRequested();
    const bool consumeMode = requested && rerevved::gpu::completion::guestProgressActive.load(std::memory_order_relaxed);
    if (residue.active && requested)
        guest::MarkOriginalResidueRingConsume();
#endif
    if (guest::ringStubsActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        const auto          site = static_cast<std::uint32_t>(ctx.lr);
        const std::uint32_t g    = ctx.r3.u32;
#if REREVVED_DEVELOPER
        guest::OriginalResidueReadiness readiness{};
        const auto                      readinessOut = residue.active ? &readiness : nullptr;
#else
        guest::OriginalResidueReadiness* const readinessOut = nullptr;
#endif
        if (guest::ready(g, guest::RingStub::Submit, site, readinessOut))
        {
            cause = guest::CensusCause::Refused;
#if REREVVED_DEVELOPER
            if (consumeMode)
            {
                const auto outcome = guest::consumeSubmit(ctx, base, completionProbe, residue, cause);
                if (outcome != guest::ConsumeOutcome::Original)
                {
                    guest::countConsumed(guest::CensusEntry::Submit, outcome);
                    return;
                }
            }
            else if (requested)
            {
                cause = guest::CensusCause::Off;
                guest::NoteRingStub(guest::RingStub::Submit, false, site, "native_ring_consume_publish needs the completion ledger");
            }
            else
#endif
            {
                guest::PublisherDiagnostic publisherDiagnostic;
                guest::RaiseDiagnostic     raiseDiagnostic;
                const auto                 path   = guest::ClassifyPublisher(guest::guestMemory, g, residue.active ? &publisherDiagnostic : nullptr);
                bool                       raised = false;
                if (path != guest::PublisherPath::Original)
                {
                    guest::ObserveCompletionStubBegin();
                    raised = guest::RaiseForDirectSubmit(guest::guestMemory, g, ctx.r7.u32, residue.active ? &raiseDiagnostic : nullptr);
                    guest::ObserveCompletionStubEnd(g, guest::CompletionThread(), ctx.r7.u32, raised);
                }
#if REREVVED_DEVELOPER
                if (residue.active)
                    residue.reason = guest::OriginalResidueSubmitReason(publisherDiagnostic, raiseDiagnostic, raised);
#endif
                if (raised)
                {
                    completionProbe.Stubbed();
                    guest::NoteTilingSubmitArm(guest::TilingArm::Direct);
                    rerevved::gpu::completion::detail::RecordDirectSubmit(ctx.r5.u32, ctx.r6.u32);
                    if (path == guest::PublisherPath::Kick)
                        guest::kick(g);
                    ctx.r3.u64 = ctx.r4.u32;
                    guest::NoteRingStub(guest::RingStub::Submit, true, site);
                    guest::CountCensusConsumed(guest::CensusEntry::Submit);
#if REREVVED_DEVELOPER
                    if (residue.active)
                        guest::NoteOriginalResidueDecision(guest::OriginalResidueFunction::Submit, residue.lr, residue.reason);
#endif
                    return;
                }
                guest::NoteRingStub(guest::RingStub::Submit, false, site, path == guest::PublisherPath::Original ? "G+0x541C or G+0x5B0C set" : "worker owns the ring: deferred chain");
            }
        }
#if REREVVED_DEVELOPER
        else if (residue.active)
            residue.reason = guest::OriginalResidueReadyReason(readiness);
#endif
    }
    guest::CountCensusOriginal(guest::CensusEntry::Submit, cause);
#if REREVVED_DEVELOPER
    if (residue.active)
        guest::NoteOriginalResidueDecision(guest::OriginalResidueFunction::Submit, residue.lr, residue.reason, requested ? guest::OriginalResidueDispatch::Original : guest::OriginalResidueDispatch::Classified);
#endif
    __imp__sub_8269BD98(ctx, base);
}

REX_HOOK_RAW(sub_826A9BA0)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
    guest::CountCensusEnter(guest::CensusEntry::Timestamp);
    if (guest::ringStubsActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        const auto          site = static_cast<std::uint32_t>(ctx.lr);
        const std::uint32_t g    = ctx.r3.u32;
        const std::uint32_t va   = ctx.r4.u32;
        if (guest::ready(g, guest::RingStub::Timestamp, site))
        {
            guest::flushIfPastLimit(ctx, base, g, 0x826A9BD4);
            rerevved::gpu::completion::detail::RecordGpuTimestamp(va, g);
            guest::NoteRingStub(guest::RingStub::Timestamp, true, site);
            guest::CountCensusConsumed(guest::CensusEntry::Timestamp);
            return;
        }
    }
    guest::CountCensusOriginal(guest::CensusEntry::Timestamp, guest::CensusCause::Inactive);
    __imp__sub_826A9BA0(ctx, base);
}

REX_HOOK_RAW(sub_826AC0A8)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
    guest::CountCensusEnter(guest::CensusEntry::TilingBegin);
    guest::CountCensusCaller(guest::CensusEntry::TilingBegin, static_cast<std::uint32_t>(ctx.lr));
    const guest::TilingBeginScope check(ctx);
    auto                          cause = guest::CensusCause::NoConsume;
    if (guest::ringStubsActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        const auto site = static_cast<std::uint32_t>(ctx.lr);
        if (guest::ready(ctx.r3.u32, guest::RingStub::TilingBegin, site))
        {
#if REREVVED_DEVELOPER
            if (guest::TilingBeginConsumeCvar())
            {
                const auto refusal = guest::BeginTilingRefusal(guest::guestMemory, ctx.r3.u32, site);
                if (refusal.empty())
                {
                    guest::NoteRingStub(guest::RingStub::TilingBegin, true, site);
                    guest::countConsumed(guest::CensusEntry::TilingBegin, guest::consumeBeginTiling(ctx, base));
                    return;
                }
                cause = guest::CensusCause::Refused;
                guest::NoteRingStub(guest::RingStub::TilingBegin, false, site, refusal);
            }
            else
#endif
                guest::NoteRingStub(guest::RingStub::TilingBegin, true, site);
        }
    }
    guest::CountCensusOriginal(guest::CensusEntry::TilingBegin, cause);
    __imp__sub_826AC0A8(ctx, base);
}

#if REREVVED_DEVELOPER
REX_HOOK_RAW(sub_8269B0E0)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
    guest::ObserveTilingBeginSave(ctx.r3.u32);
    __imp__sub_8269B0E0(ctx, base);
}
#endif

REX_HOOK_RAW(sub_826AC218)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
    guest::CountCensusEnter(guest::CensusEntry::TilingEnd);
    guest::CountCensusCaller(guest::CensusEntry::TilingEnd, static_cast<std::uint32_t>(ctx.lr));
    auto                            cause = guest::CensusCause::Inactive;
    const guest::CompletionScope    completionProbe(0x826AC218, ctx);
    const guest::TilingBracketScope tilingProbe(ctx.r3.u32, ctx.r3.u64);
    guest::TilingEndScope           endCheck(ctx);
    if (guest::TileListObservationRequested()) [[unlikely]]
        guest::ObserveTileList(guest::guestMemory, ctx.r3.u32);
    const bool guestTurn = guest::TilingEndGuestTurn();
    if (!guestTurn && guest::ringStubsActive.load(std::memory_order_relaxed)) [[unlikely]]
    {
        const auto          site = static_cast<std::uint32_t>(ctx.lr);
        const std::uint32_t g    = ctx.r3.u32;
        if (guest::ready(g, guest::RingStub::TilingEnd, site))
        {
            cause = guest::CensusCause::Refused;
            if (guest::endTiling(ctx, base, g, site))
            {
                completionProbe.Stubbed();
                endCheck.Consumed();
                guest::CountCensusConsumed(guest::CensusEntry::TilingEnd);
                return;
            }
        }
    }
    guest::CountCensusOriginal(guest::CensusEntry::TilingEnd, guestTurn ? guest::CensusCause::Off : cause);
    __imp__sub_826AC218(ctx, base);
}

REX_HOOK_RAW(sub_826AB740)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
    guest::CountCensusEnter(guest::CensusEntry::TokenHandler);
    const bool active = guest::ringStubsActive.load(std::memory_order_relaxed);
    if (active) [[unlikely]]
        guest::NoteRingStub(guest::RingStub::TilingTokens,
                            guest::validatedDevice.load(std::memory_order_acquire) != 0,
                            static_cast<std::uint32_t>(ctx.lr),
                            "before a device was checked");
    auto cause = guest::CensusCause::NoConsume;
#if REREVVED_DEVELOPER
    // A developer build has a consume path: with its option off the call counts off, as the
    // other option-gated consumes do.
    cause = guest::CensusCause::Off;
    if (guest::TokenHandlerConsumeCvar()) [[unlikely]]
    {
        cause = active ? guest::CensusCause::Refused : guest::CensusCause::Inactive;
        if (active)
        {
            // The entry count needs an outcome: an exception out of a live guest callee is a
            // fault of this call, counted and rethrown unchanged.
            guest::ConsumeOutcome outcome = guest::ConsumeOutcome::Original;
            try
            {
                outcome = guest::consumeTokenHandler(ctx, base, cause);
            }
            catch (...)
            {
                guest::CountCensusFault(guest::CensusEntry::TokenHandler);
                throw;
            }
            switch (outcome)
            {
                case guest::ConsumeOutcome::Consumed:
                    guest::CountCensusConsumed(guest::CensusEntry::TokenHandler);
                    return;
                case guest::ConsumeOutcome::Faulted:
                    guest::CountCensusFault(guest::CensusEntry::TokenHandler);
                    return;
                case guest::ConsumeOutcome::Original:
                    break;
            }
        }
    }
#endif
    guest::CountCensusOriginal(guest::CensusEntry::TokenHandler, cause);
    __imp__sub_826AB740(ctx, base);
}

REX_HOOK_RAW(sub_8269B118)
{
    [[maybe_unused]] const guest::HookDepthGuard hookDepth(guest::HookFamily::Ring);
#if REREVVED_DEVELOPER
    guest::ObserveTilingEndRestore(ctx.lr);
    guest::CountCensusEnter(guest::CensusEntry::TilingRestore);
    if (guest::TilingRestoreReportingRequested()) [[unlikely]]
    {
        guest::NoteTilingRestoreEnter();
        const bool diagnostics = guest::TilingRestoreConsumeRequested() && !guest::TilingRestoreExitCheckRequested() &&
                                 guest::DeveloperRecorderActive();
        if (guest::ConsumeTilingRestore(ctx, diagnostics))
        {
            guest::CountCensusConsumed(guest::CensusEntry::TilingRestore);
            return;
        }
        guest::CountCensusOriginal(guest::CensusEntry::TilingRestore,
                                   !guest::TilingRestoreConsumeRequested()                  ? guest::CensusCause::Off
                                   : guest::ringStubsActive.load(std::memory_order_relaxed) ? guest::CensusCause::Refused
                                                                                            : guest::CensusCause::Inactive);
        const guest::TilingRestoreExitScope exit(ctx);
        guest::NoteTilingRestoreOriginal();
        __imp__sub_8269B118(ctx, base);
        return;
    }
    guest::CountCensusOriginal(guest::CensusEntry::TilingRestore, guest::CensusCause::Off);
#endif
    __imp__sub_8269B118(ctx, base);
}
