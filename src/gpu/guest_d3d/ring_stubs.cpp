#include "ring_stubs.h"

#include "original_census.h"

#include "gpu/diagnostics/wait_windows.h"

#if REREVVED_DEVELOPER
#include "original_residue_probe.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <format>
#include <initializer_list>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

REXCVAR_DEFINE_BOOL(native_ring_stubs,
                    true,
                    "ReRevved",
                    "On by default for renderer=native: run the guest ring helpers, fences, callbacks, timestamps and the VdSwap call without "
                    "ring or PM4 writes; the completion ledger still completes them")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if REREVVED_DEVELOPER
REXCVAR_DEFINE_BOOL(native_ring_consume_publish,
                    true,
                    "ReRevved",
                    "On by default with native_ring_stubs: run Publish 0x8269C400 and Submit 0x8269BD98 on the host, keeping their CPU stores and dropping the PM4 bytes")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_tiling_begin_consume,
                    true,
                    "ReRevved",
                    "On by default with native_ring_stubs: run BeginTiling 0x826AC0A8 on the host with its guest children; the worker, its callbacks and EndTiling are unchanged")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_consume_token_handler,
                    true,
                    "ReRevved",
                    "On by default, with native_ring_stubs: run the replay worker's token handler 0x826AB740 on the host for the tokens it models "
                    "(0x80, 0x81, 0x83 to 0x89, links and the terminator). A list the host cannot walk whole (another token, an inaccessible word, field or stack) goes to Original from entry; "
                    "a list that turns unmodelled under the walk hands the rest to Original from that word")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(native_consume_worker_kick,
                    true,
                    "ReRevved",
                    "On by default, needs native_consume_token_handler: run the worker kick 0x826AC020 on the host with the guest's stores, "
                    "diagnostic calls and KeSetEvent, so the guest worker still wakes. The call goes to Original when the device is not the validated one "
                    "or a word it touches is not accessible")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

namespace rerevved::gpu::guest_d3d
{

namespace
{

using namespace ring_layout;

std::array<std::atomic<std::uint64_t>, kRingStubCount> stubbedCalls{};
std::array<std::atomic<std::uint64_t>, kRingStubCount> originalCalls{};

std::array<std::atomic<std::uint64_t>, kPresentOutcomeCount> presentOutcomes{};

std::mutex                         servicesMutex;
std::shared_ptr<IRingStubServices> publishedServices;
bool                               stubsDisabled = false;
std::atomic<RingStubRunner>        stubRunner{ nullptr };

} // namespace

std::atomic<bool>          ringStubsActive{ false };
std::atomic<std::uint32_t> ringStubsValidatedDevice{ 0 };

namespace
{

std::atomic<std::uint32_t>      ringStubLeases{ 0 };
std::atomic<RingStubLeaseProbe> ringStubLeaseProbe{ nullptr };
thread_local std::uint32_t      ownRingStubLeases = 0;
constexpr std::chrono::seconds  kLeaseDrainTimeout{ 5 };

// Call with ringStubsActive cleared and no lock held, so a consume that needs a lease is not starved.
void DrainRingStubLeases(std::string_view who) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + kLeaseDrainTimeout;
    while (ringStubLeases.load(std::memory_order_seq_cst) > ownRingStubLeases)
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            REXLOG_ERROR("native_ring_stubs: {} stopped waiting for {} consume lease(s) after {} s", who, ringStubLeases.load() - ownRingStubLeases, kLeaseDrainTimeout.count());
            return;
        }
        std::this_thread::yield();
    }
}

} // namespace

void SetRingStubLeaseProbe(RingStubLeaseProbe probe) noexcept
{
    ringStubLeaseProbe.store(probe, std::memory_order_relaxed);
}

bool AcquireRingStubLease() noexcept
{
    ringStubLeases.fetch_add(1, std::memory_order_seq_cst);
    if (const auto probe = ringStubLeaseProbe.load(std::memory_order_relaxed)) [[unlikely]]
        probe();
    if (!ringStubsActive.load(std::memory_order_seq_cst))
    {
        ringStubLeases.fetch_sub(1, std::memory_order_seq_cst);
        return false;
    }
    ++ownRingStubLeases;
    return true;
}

void ReleaseRingStubLease() noexcept
{
    --ownRingStubLeases;
    ringStubLeases.fetch_sub(1, std::memory_order_seq_cst);
}

void RegisterRingStubRunner(RingStubRunner runner) noexcept
{
    stubRunner.store(runner, std::memory_order_release);
}

bool RunRingStub(std::uint32_t address, PPCContext& ctx, std::uint8_t* base) noexcept
{
    const auto runner = stubRunner.load(std::memory_order_acquire);
    if (!runner)
    {
        CountCensusOriginal(RoutedCensusEntry(address), CensusCause::Exception);
        return false;
    }
    return runner(address, ctx, base);
}

void FailStopAfterEffect(CensusEntry entry, std::uint32_t address) noexcept
{
    CountCensusFault(entry);
    REXLOG_ERROR("native_ring_stubs: exception after the first effect of {:08X}, terminating", address);
    std::terminate();
}

void CountRingStub(RingStub stub, bool stubbed) noexcept
{
    auto& counts = stubbed ? stubbedCalls : originalCalls;
    counts[static_cast<std::size_t>(stub)].fetch_add(1, std::memory_order_relaxed);
}

void CountPresentOutcome(PresentOutcome outcome) noexcept
{
    presentOutcomes[static_cast<std::size_t>(outcome)].fetch_add(1, std::memory_order_relaxed);
}

RingStubCounts TakeRingStubCounts() noexcept
{
    RingStubCounts counts;
    for (std::size_t i = 0; i < kRingStubCount; ++i)
    {
        counts.stubbed[i]  = stubbedCalls[i].exchange(0, std::memory_order_relaxed);
        counts.original[i] = originalCalls[i].exchange(0, std::memory_order_relaxed);
    }
    // Read outcomes before the entry count: a call in flight at a take can split across windows.
    for (std::size_t i = kPresentOutcomeCount; i-- > 0;)
        counts.present[i] = presentOutcomes[i].exchange(0, std::memory_order_relaxed);
    return counts;
}

std::string FormatRingStubCounts(const RingStubCounts& counts)
{
    std::string fields;
    for (std::size_t i = 0; i < kRingStubCount; ++i)
    {
        const std::string_view prefix = i < kFirstTilingCounter ? " stub_" : " ";
        if (counts.stubbed[i])
        {
            fields += prefix;
            fields += kRingStubNames[i];
            fields += '=';
            fields += std::to_string(counts.stubbed[i]);
        }
        if (counts.original[i])
        {
            fields += prefix;
            fields += kRingStubNames[i];
            fields += "_original=";
            fields += std::to_string(counts.original[i]);
        }
    }
    for (std::size_t i = 0; i < kPresentOutcomeCount; ++i)
    {
        if (counts.present[i])
        {
            fields += ' ';
            fields += kPresentOutcomeNames[i];
            fields += '=';
            fields += std::to_string(counts.present[i]);
        }
    }
    return fields;
}

bool RingStubsRequested() noexcept
{
    return REXCVAR_GET(native_ring_stubs);
}

void PublishRingStubServices(std::shared_ptr<IRingStubServices> services)
{
    std::lock_guard lock(servicesMutex);
    publishedServices = std::move(services);
    stubsDisabled     = false;
    ringStubsActive.store(publishedServices != nullptr, std::memory_order_seq_cst);
#if REREVVED_DEVELOPER
    LatchWorkerKickConsume();
    if (RingConsumeCvar())
        RetireRingConsumeMonitor();
#endif
}

void WithdrawRingStubServices()
{
    {
        std::lock_guard lock(servicesMutex);
        ringStubsActive.store(false, std::memory_order_seq_cst);
    }
    DrainRingStubLeases("withdrawal");
    std::lock_guard lock(servicesMutex);
    publishedServices.reset();
#if REREVVED_DEVELOPER
    if (RingConsumeCvar())
        RetireRingConsumeMonitor();
#endif
}

std::shared_ptr<IRingStubServices> CurrentRingStubServices()
{
    std::lock_guard lock(servicesMutex);
    return publishedServices;
}

void DisableRingStubs(std::string_view reason)
{
    {
        std::lock_guard lock(servicesMutex);
        if (stubsDisabled)
            return;
        stubsDisabled = true;
        ringStubsActive.store(false, std::memory_order_seq_cst);
    }
    DrainRingStubLeases("disable");
#if REREVVED_DEVELOPER
    if (RingConsumeCvar())
        RetireRingConsumeMonitor();
#endif
    REXLOG_ERROR("native_ring_stubs: disabled for this session, every ring helper runs Original; the completion ledger keeps its records: {}", reason);
}

RingLayoutCheck CheckRingLayout(IRingStubMemory& memory, std::uint32_t g)
{
    const auto fail = [](RingLayout verdict, std::string detail)
    {
        return RingLayoutCheck{ verdict, std::move(detail) };
    };
    if (g < 0x10000 || g > 0xFFFFFFFFU - kDeviceEnd || !memory.Read32(g) || !memory.Read32(g + kDeviceEnd - 4))
        return fail(RingLayout::Mismatch, std::format("device {:#010x} unreadable", g));
    const auto global = memory.Read32(kDeviceGlobal);
    if (!global)
        return fail(RingLayout::Mismatch, "device global 0x820009f0 unreadable");
    const auto device = *global ? memory.Read32(*global) : std::optional<std::uint32_t>{ 0 };
    if (!device)
        return fail(RingLayout::Mismatch, std::format("device global {:#010x} unreadable", *global));
    if (*device == 0)
        return fail(RingLayout::NotReady, "device global not published");
    if (*device != g)
        return fail(RingLayout::Mismatch, std::format("device global names {:#010x}, not {:#010x}", *device, g));
    const auto block   = memory.Read32(g + kProgressBlock);
    const auto scratch = memory.Read32(g + kScratchBlock);
    if (!block || !scratch)
        return fail(RingLayout::Mismatch, "block pointers unreadable");
    if (*block == 0 || *scratch == 0)
        return fail(RingLayout::NotReady, "progress or scratch block not allocated");
    if (!memory.Physical(*block) || !memory.Read32(*block + kTimestampEnd - 4))
        return fail(RingLayout::Mismatch, std::format("progress block {:#010x} unmapped", *block));
    if (!memory.Physical(*scratch) || !memory.Read32(*scratch + 0x1C))
        return fail(RingLayout::Mismatch, std::format("scratch block {:#010x} unmapped", *scratch));
    const auto mask = memory.Read32(g + kRingMask);
    if (!mask || *mask == 0 || (*mask & (*mask + 1)) != 0)
        return fail(RingLayout::Mismatch, std::format("ring mask {:#x} is not 2^n - 1", mask.value_or(0)));
    const auto fence = memory.Read32(g + kNextFence);
    if (!fence || (*fence & 1) == 0)
        return fail(RingLayout::Mismatch, std::format("next fence {:#x} is not odd", fence.value_or(0)));
    return {};
}

bool ApplyFenceFields(IRingStubMemory& memory, std::uint32_t g, bool* stored)
{
    const auto block  = memory.Read32(g + kProgressBlock);
    const auto fence  = memory.Read32(g + kNextFence);
    const auto cursor = memory.Read32(g + kCursor);
    const auto low    = memory.Read32(g + kFenceLow);
    const auto sink   = memory.Read32(g + kCpuFenceSink);
    const auto high   = memory.Read8(g + kModeHigh);
    if (!block || !fence || !cursor || !low || !sink || !high || !memory.Read32(*block))
        return false;
    const auto store = [&](std::uint32_t address, std::uint32_t value)
    {
        const bool written = memory.Write32(address, value);
        if (written)
            *stored = true;
        return written;
    };
    if (!store(g + kFenceCursorCopy, *cursor) || !store(g + kFenceLowCopy, *low))
        return false;
    if (*sink == 0 && (*high & kModeCpuFence) && (!store(*block + kFenceOffset, *fence) || !store(*block + kFenceCursorOffset, *cursor | (*low & 3))))
        return false;
    return store(g + kNextFence, *fence + 2);
}

PublishBranch ClassifyPublish(IRingStubMemory& memory, std::uint32_t g, PublishDiagnostic* diagnostic)
{
    const auto high   = memory.Read8(g + kModeHigh);
    const auto low    = memory.Read8(g + kModeLow);
    const auto tiling = memory.Read32(g + kTiling);
    const auto result = [&](PublishBranch branch)
    {
        if (diagnostic)
            *diagnostic = { static_cast<std::uint8_t>((high.has_value() ? 1 : 0) | (low.has_value() ? 2 : 0) | (tiling.has_value() ? 4 : 0)), high.value_or(0), low.value_or(0), tiling.value_or(0), branch };
        return branch;
    };
    if (!high || !low || !tiling)
        return result(PublishBranch::Unreadable);
    if (*high & kModeRingStarved)
        return result(PublishBranch::Starved);
    if (*low & kModeLowRecording)
        return result(PublishBranch::Recording);
    return result(*tiling ? PublishBranch::Tiling : PublishBranch::Submit);
}

std::optional<Coherency> TakeCoherency(IRingStubMemory& memory, std::uint32_t g)
{
    const auto tiling = memory.Read32(g + kTiling);
    const auto low    = memory.Read8(g + kModeLow);
    if (!tiling || !low || *tiling || (*low & kModeLowRecording))
        return std::nullopt;
    return SwapCoherency(memory, g);
}

std::optional<Coherency> SwapCoherency(IRingStubMemory& memory, std::uint32_t g)
{
    const auto extra = memory.Read8(g + kModeExtra);
    if (!extra)
        return std::nullopt;
    Coherency coherency;
    coherency.extra = (*extra & kModeExtraCoherent) != 0;
    // 0x8269B3F8 swaps the range empty only when one is pending.
    const auto range = memory.Read32(g + kCoherencyRange);
    const auto end   = memory.Read32(g + kCoherencyRange + 4);
    if (!range || !end)
        return std::nullopt;
    if (((std::uint64_t(*range) << 32) | *end) != kEmptyCoherencyRange)
    {
        const auto taken = memory.Exchange64(g + kCoherencyRange, kEmptyCoherencyRange);
        if (!taken)
            return std::nullopt;
        coherency.range = *taken != kEmptyCoherencyRange;
    }
    return coherency;
}

std::optional<std::uint32_t> CpuFenceSwitch(IRingStubMemory& memory, std::uint32_t g)
{
    const auto low    = memory.Read8(g + kModeLow);
    const auto high   = memory.Read8(g + kModeHigh);
    const auto global = memory.Read32(kCpuFenceGlobal);
    const auto fence  = memory.Read32(g + kNextFence);
    if (!low || !high || !global || !fence || (*low & kModeLowRecording) || *global == 0 || (*high & kModeCpuFence))
        return std::nullopt;
    return *fence - 2;
}

bool SetCpuFenceMode(IRingStubMemory& memory, std::uint32_t g)
{
    const auto high = memory.Read8(g + kModeHigh);
    return high && memory.Write8(g + kModeHigh, *high | kModeCpuFence);
}

std::optional<bool> CursorPastLimit(IRingStubMemory& memory, std::uint32_t g)
{
    const auto cursor = memory.Read32(g + kCursor);
    const auto limit  = memory.Read32(g + kCursorLimit);
    if (!cursor || !limit)
        return std::nullopt;
    return *cursor > *limit;
}

std::optional<std::uint32_t> RingSpaceWait(IRingStubMemory& memory, std::uint32_t g, std::uint32_t start, std::uint32_t count)
{
    const auto mask = memory.Read32(g + kRingMask);
    if (!mask)
        return std::nullopt;
    return (start + count) & *mask;
}

PublisherPath ClassifyPublisher(IRingStubMemory& memory, std::uint32_t g, PublisherDiagnostic* diagnostic)
{
    const auto sink     = memory.Read32(g + kCpuFenceSink);
    const auto callback = memory.Read32(g + kRingCallback);
    const auto high     = memory.Read8(g + kModeHigh);
    const auto result   = [&](PublisherPath path)
    {
        if (diagnostic)
            *diagnostic = { static_cast<std::uint8_t>((sink.has_value() ? 1 : 0) | (callback.has_value() ? 2 : 0) | (high.has_value() ? 4 : 0)), sink.value_or(0), callback.value_or(0), high.value_or(0), path };
        return path;
    };
    if (!sink || !callback || !high || *sink != 0)
        return result(PublisherPath::Original);
    if (*high & kModeCpuFence)
        return result(PublisherPath::Silent);
    return result(*callback == 0 ? PublisherPath::Kick : PublisherPath::Original);
}

bool RaiseForDirectSubmit(IRingStubMemory& memory, std::uint32_t g, std::uint32_t raise, RaiseDiagnostic* diagnostic)
{
    const auto pending = memory.Read32(g + kWorkerPending);
    if (diagnostic)
        *diagnostic = { pending.has_value(), pending.value_or(0), false, false };
    if (!pending || *pending != 0)
        return false;
    if (raise == 0)
        return true;
    const bool written = memory.Write32(g + kWorkerPending, raise);
    if (diagnostic)
    {
        diagnostic->attemptedWrite = true;
        diagnostic->writeSucceeded = written;
    }
    return written;
}

bool DirectWriterIsStubbed(IRingStubMemory& memory, std::uint32_t g, std::uint32_t returnAddress)
{
    const auto sink     = memory.Read32(g + kCpuFenceSink);
    const auto callback = memory.Read32(g + kRingCallback);
    return returnAddress != kRingInitWriterReturn && sink && callback && *sink == 0 && *callback == 0;
}

std::optional<std::uint32_t> CallbackCursor(IRingStubMemory& memory, std::uint32_t g, std::uint32_t cursor, std::uint32_t flags)
{
    const auto global    = memory.Read32(kDeviceGlobal);
    const auto device    = global ? memory.Read32(*global) : std::nullopt;
    const auto scratch   = device ? memory.Read32(*device + kScratchBlock) : std::nullopt;
    const auto predicate = memory.Read32(g + kPredicate);
    if (!scratch || !*scratch || !memory.Physical(*scratch) || !predicate || (*predicate && !memory.Read32(g + kPredicateMask)))
        return std::nullopt;
    return cursor + 4 * CallbackEmitterDwords(NormalizeCallbackFlags(flags));
}

std::optional<PreSwapPlan> PlanPreSwap(IRingStubMemory& memory, std::uint32_t g, std::uint32_t flipAddress, std::string* refusal)
{
    const auto refuse = [&](std::string detail) -> std::optional<PreSwapPlan>
    {
        if (refusal)
            *refusal = std::move(detail);
        return std::nullopt;
    };
    const auto timing   = memory.Read32(g + kTimingMode);
    const auto interval = memory.Read32(g + kSwapInterval);
    const auto flags    = memory.Read32(g + kSwapFlags);
    if (!timing || !interval || !flags)
        return refuse("state unreadable");
    if (*timing == 2)
        return refuse("timestamp mode 2");
    std::uint32_t code = 0;
    switch (*interval)
    {
        case 0:
        case 1:
            code = 1;
            break;
        case 2:
            code = 2;
            break;
        case 4:
            code = 3;
            break;
        case 0x80000000:
            code = 0;
            break;
        default:
            return refuse(std::format("swap interval {:#x}", *interval));
    }
    return PreSwapPlan{ .parameter = (code << 8) | ((*flags >> 23) & 0x7F) | flipAddress, .interval = code };
}

bool FinishPreSwap(IRingStubMemory& memory, std::uint32_t g)
{
    const auto high = memory.Read8(g + kModeHigh);
    return high && memory.Write8(g + kModeHigh, *high | kModePreSwapDone);
}

std::optional<std::uint32_t> EndTilingCallbackParameter(IRingStubMemory& memory, std::uint32_t g)
{
    const auto head = memory.Read32(g + kTileList);
    if (!head)
        return std::nullopt;
    return *head ? CommandBufferPhysical(*head) + 0xC0000000U : 0;
}

std::optional<std::uint32_t> WorkerQueueDepth(IRingStubMemory& memory, std::uint32_t threadPointer)
{
    // 0x826AC020: Q = *(*0x820009F0) + 0x2C3C + 0x50 * the byte at r13+0x10C.
    const auto global = memory.Read32(kDeviceGlobal);
    const auto cpu    = memory.Read8(threadPointer + kThreadCpuIndex);
    if (!global || !cpu || !*global)
        return std::nullopt;
    const auto device = memory.Read32(*global);
    if (!device || !*device)
        return std::nullopt;
    const std::uint32_t queue  = *device + kWorkerQueueBase + kWorkerQueueStride * *cpu;
    const auto          pushed = memory.Read32(queue + kWorkerQueuePushed);
    const auto          popped = memory.Read32(queue + kWorkerQueuePopped);
    if (!pushed || !popped)
        return std::nullopt;
    return *pushed - *popped;
}

std::optional<bool> EndTilingSubmitsCallback(IRingStubMemory& memory, std::uint32_t g)
{
    const auto sink = memory.Read32(g + kCpuFenceSink);
    const auto high = memory.Read8(g + kModeHigh);
    if (!sink || !high)
        return std::nullopt;
    return *sink != 0 || (*high & kModeCpuFence) == 0;
}

bool EndTilingState(IRingStubMemory& memory, std::uint32_t g)
{
    return memory.Write32(g + kTiling, 0) && memory.Write32(g + kTilingNext, 0);
}

std::uint32_t RingStubLeaseCountForTesting() noexcept
{
    return ringStubLeases.load(std::memory_order_seq_cst);
}

#if REREVVED_DEVELOPER

bool RingConsumeCvar() noexcept
{
    return REXCVAR_GET(native_ring_consume_publish);
}

bool TilingBeginConsumeCvar() noexcept
{
    return REXCVAR_GET(native_tiling_begin_consume);
}

bool TokenHandlerConsumeCvar() noexcept
{
    return REXCVAR_GET(native_consume_token_handler);
}

static std::atomic<bool> workerKickConsumeLatched{ false };

void LatchWorkerKickConsume() noexcept
{
    workerKickConsumeLatched.store(REXCVAR_GET(native_consume_worker_kick), std::memory_order_relaxed);
}

bool WorkerKickConsumeRequested() noexcept
{
    return workerKickConsumeLatched.load(std::memory_order_relaxed);
}

OriginalResidueReason SubmitRefusalResidueReason(RingConsumeRefusal refusal) noexcept
{
    switch (refusal)
    {
        case RingConsumeRefusal::PendingUnwritable:
            return OriginalResidueReason::RaiseWriteFailed;
        case RingConsumeRefusal::LockStorage:
            return OriginalResidueReason::LockStorage;
        case RingConsumeRefusal::TokenStorage:
            return OriginalResidueReason::TokenStorage;
        case RingConsumeRefusal::TokenWrap:
            return OriginalResidueReason::TokenWrap;
        case RingConsumeRefusal::ListLink:
            return OriginalResidueReason::ListStorage;
        default:
            return OriginalResidueReason::PendingNonzero;
    }
}

RingConsumeRefusal PlanPublishConsume(IRingStubMemory& memory, std::uint32_t g, PublishBranch branch, PublishConsumePlan& plan)
{
    plan        = {};
    plan.branch = branch;
    if (branch == PublishBranch::Recording)
        return RingConsumeRefusal::Recording;
    if (branch == PublishBranch::Unreadable)
        return RingConsumeRefusal::Unclassified;
    const auto cursor = memory.Read32(g + kCursor);
    if (!cursor)
        return RingConsumeRefusal::Cursor;
    const auto start = memory.Read32(g + kTailStart);
    if (!start)
        return RingConsumeRefusal::Start;
    if (!memory.Read32(g + kCursorLimit))
        return RingConsumeRefusal::Limit;
    if (!memory.Writable32(g + kCursor) || !memory.Writable32(g + kTailStart))
        return RingConsumeRefusal::TailStorage;
    // The Submit branch's fence would complete on the CPU ahead of the host draws.
    if (branch == PublishBranch::Submit && FenceRunsInCpuMode(memory, g))
        return RingConsumeRefusal::CpuFence;
    plan.cursor   = *cursor;
    plan.start    = *start;
    plan.next     = std::uint64_t{ *cursor } + 4;
    plan.physical = CommandBufferPhysical(*start);
    if (branch != PublishBranch::Tiling)
        return RingConsumeRefusal::None;
    plan.count = static_cast<std::int32_t>(static_cast<std::uint32_t>(plan.next - *start)) >> 2;
    if (plan.count == 0)
        return RingConsumeRefusal::None;
    const auto head  = memory.Read32(g + kListEnd);
    const auto limit = memory.Read32(g + kListLimit);
    if (!head)
        return RingConsumeRefusal::ListHead;
    if (!limit)
        return RingConsumeRefusal::ListLimit;
    plan.listEnd   = *head;
    plan.listLimit = *limit;
    plan.growth    = static_cast<std::uint32_t>(*head + 8) > *limit;
    if (!memory.Writable32(g + kListEnd) || (!plan.growth && (!memory.Writable32(*head) || !memory.Writable32(*head + 4))))
        return RingConsumeRefusal::ListStorage;
    return RingConsumeRefusal::None;
}

bool StoreTilingSegment(IRingStubMemory& memory, std::uint32_t g, std::uint32_t listEnd, std::uint32_t physical, std::int32_t count)
{
    return memory.Write32(listEnd + 4, physical) && memory.Write32(listEnd, static_cast<std::uint32_t>(count) | 0x81000000U) && memory.Write32(g + kListEnd, listEnd + 8);
}

std::string_view BeginTilingRefusal(IRingStubMemory& memory, std::uint32_t g, std::uint32_t caller)
{
    if (caller != 0x8269D280)
        return "BeginTiling caller";
    const auto count = memory.Read32(g + kTileRectCount);
    if (!count)
        return "rectangle count unreadable";
    if (*count == 0)
        return "no rectangles";
    if (*count > kBeginRecordCapacity)
        return "rectangles past the record";
    return {};
}

bool StoreBeginTilingState(IRingStubMemory& memory, std::uint32_t g)
{
    const auto flag = memory.Read32(g + kFenceLowCopy);
    if (!flag || !memory.Write32(g + kTilingNext, *flag + 1))
        return false;
    const auto tiling = memory.Read32(g + kFenceCursorCopy);
    if (!tiling || !memory.Write32(g + kTiling, *tiling))
        return false;
    for (std::uint32_t i = 0; i < 5; ++i)
    {
        const auto word = memory.Read32(g + kTileList + 4 * i);
        if (!word || !memory.Write32(g + kPreviousList + 4 * i, *word))
            return false;
    }
    return true;
}

bool StoreBeginTilingRecord(IRingStubMemory& memory, std::uint32_t g, std::uint32_t record)
{
    if (!memory.Write32(record, 0x80000000U))
        return false;
    const auto flags = memory.Read32(g + kTileFlags);
    if (!flags || !memory.Write32(record + 4, *flags))
        return false;
    const auto stored = memory.Read32(g + kTileRectCount);
    if (!stored || !memory.Write32(record + 8, *stored))
        return false;
    auto       count   = memory.Read32(g + kTileRectCount);
    const auto originX = memory.Read32(g + kTileOriginX);
    const auto originY = memory.Read32(g + kTileOriginY);
    if (!count || !originX || !originY)
        return false;
    for (std::uint32_t i = 0; i < *count;)
    {
        for (std::uint32_t word = 0; word < 4; ++word)
        {
            const auto value = memory.Read32(g + kTileRects + 16 * i + 4 * word);
            if (!value || !memory.Write32(record + kBeginRecordRects + 16 * i + 4 * word, *value - (word & 1 ? *originY : *originX)))
                return false;
        }
        ++i;
        count = memory.Read32(g + kTileRectCount);
        if (!count)
            return false;
    }
    return memory.Write32(g + kListEnd, record + kBeginRecordBytes);
}

constexpr std::uint32_t kRangeBudget = 4096;

// The worker words the walk reads or writes: W+0x30 (flags) through W+0x177 (the saved loop cursor).
constexpr std::uint64_t kWorkerSpan = 0x148;

WorkerWalk WalkWorkerTokens(IRingStubMemory& memory, IWorkerTokenEffects& effects, std::uint64_t w, std::uint64_t cursor, const WorkerWalkOptions& options)
{
    using namespace worker_layout;
    WorkerWalk    walk;
    std::uint64_t c     = cursor; // r31: 64-bit adds, 32-bit addresses, as the guest has it
    std::uint32_t steps = 0;
    std::uint32_t bad   = 0;
    std::uint32_t seen  = 0;
    const auto    low   = [](std::uint64_t value)
    {
        return static_cast<std::uint32_t>(value);
    };
    const auto stop = [&](WorkerWalkEnd end, WorkerRefusal refusal = WorkerRefusal::None)
    {
        walk.end     = end;
        walk.cursor  = c;
        walk.refusal = refusal;
        walk.address = bad;
        walk.word    = seen;
        return walk;
    };
    const auto field = [&](std::uint32_t offset)
    {
        return low(w + offset);
    };
    const auto span = [](std::uint32_t address, std::uint64_t bytes)
    {
        return GuestSpanKey(address, bytes);
    };
    const auto read = [&](std::uint32_t address)
    {
        const auto word = memory.Read32(address);
        if (!word)
            bad = address;
        return word;
    };
    const auto writable = [&](std::uint32_t address)
    {
        const bool ok = memory.Writable32(address);
        if (!ok)
            bad = address;
        return ok;
    };
    const auto reachable = [&](WorkerCallee callee)
    {
        if (effects.Reachable(callee))
            return true;
        bad = effects.Unreachable();
        return false;
    };
    // Words a token reads and fields it writes are checked before its first effect, so a refusal leaves
    // the token whole for Original; a fault in a guest callee's own later accesses is Original's.
    const auto usable = [&](std::initializer_list<std::uint32_t> reads, std::initializer_list<std::uint32_t> writes)
    {
        return std::all_of(reads.begin(), reads.end(), [&](std::uint32_t address)
                           {
                               return read(address).has_value();
                           }) &&
               std::all_of(writes.begin(), writes.end(), [&](std::uint32_t address)
                           {
                               return writable(address);
                           });
    };
    const auto store = [&](std::uint32_t offset, std::uint32_t value)
    {
        return memory.Write32(field(offset), value);
    };
    // The preflight runs live after the prescan, so it must not throw: its storage is fixed. A store onto
    // the handler's stack or onto a word the walk used to find its targets refuses the call.
    std::uint32_t                               budget = 0;
    std::array<std::uint64_t, 2 * kRangeBudget> addressWords;
    std::array<std::uint64_t, kRangeBudget>     targets;
    std::size_t                                 addressCount = 0, targetCount = 0;
    WorkerRefusal                               structural = WorkerRefusal::None;
    std::optional<std::uint64_t>                workerKey, stackKey;
    const auto                                  spend = [&]
    {
        if (budget == 0)
            return false;
        --budget;
        return true;
    };
    // A range word must be one span inside one view (else alias), clear of the handler's stack (else
    // stack) and of earlier prescan range outputs (else alias). The key is checked first, so a span
    // with no key is an alias whatever else fails.
    const auto checkedWord = [&](std::uint32_t address) -> std::optional<std::uint64_t>
    {
        const auto key = span(address, 4);
        if (!key)
        {
            structural = WorkerRefusal::Alias;
            return std::nullopt;
        }
        if (stackKey && GuestKeysOverlap(*key, 4, *stackKey, options.stackBytes))
        {
            structural = WorkerRefusal::Stack;
            return std::nullopt;
        }
        if (options.outputs && !options.outputs->empty())
        {
            const auto it = options.outputs->lower_bound(*key - 3);
            if (it != options.outputs->end() && *it <= *key + 3)
            {
                structural = WorkerRefusal::Alias;
                return std::nullopt;
            }
        }
        return key;
    };
    const auto unreadCause = [&]
    {
        return structural != WorkerRefusal::None ? structural : WorkerRefusal::Unreadable;
    };
    const auto addressed = [&](std::uint32_t address) -> std::optional<std::uint32_t>
    {
        if (addressCount == addressWords.size())
            return std::nullopt;
        const auto key = checkedWord(address);
        if (!key)
            return std::nullopt;
        addressWords[addressCount++] = *key;
        return read(address);
    };
    const auto headReadable = [&](std::uint32_t head)
    {
        for (;;)
        {
            if (!spend())
                return WorkerRefusal::Bound;
            const auto end = addressed(head);
            if (!end)
                return unreadCause();
            std::uint32_t cursorAt = head + 4;
            while (cursorAt < *end)
            {
                if (!spend())
                    return WorkerRefusal::Bound;
                const auto pointer = addressed(cursorAt);
                if (!pointer)
                    return unreadCause();
                if (!checkedWord(cursorAt + 4) || !checkedWord(cursorAt + 8))
                    return structural;
                const auto key = span(*pointer + 8, 4);
                if (!key)
                    return WorkerRefusal::Alias;
                if (!read(cursorAt + 4) || !read(cursorAt + 8) || !writable(*pointer + 8))
                    return WorkerRefusal::Unreadable;
                if (targetCount == targets.size())
                    return WorkerRefusal::Bound;
                targets[targetCount++] = *key;
                cursorAt += 16;
            }
            const auto next = addressed(cursorAt);
            if (!next)
                return unreadCause();
            if (*next == 0xC0000000U)
                return WorkerRefusal::None;
            head = *next;
        }
    };
    const auto secondReadable = [&](std::uint32_t list)
    {
        for (;;)
        {
            if (!spend())
                return WorkerRefusal::Bound;
            const auto end = addressed(list);
            if (!end)
                return unreadCause();
            std::uint32_t at = list + 4;
            while (at < *end)
            {
                if (!spend())
                    return WorkerRefusal::Bound;
                const auto head = addressed(at);
                if (!head)
                    return unreadCause();
                if (const auto refusal = headReadable(*head); refusal != WorkerRefusal::None)
                    return refusal;
                at += 4;
            }
            const auto next = addressed(at);
            if (!next)
                return unreadCause();
            if (*next == 0xC0000000U)
                return WorkerRefusal::None;
            list = *next;
        }
    };
    const auto rangeRefusal = [&](std::uint32_t first, std::uint32_t second)
    {
        budget       = kRangeBudget;
        addressCount = targetCount = 0;
        structural                 = WorkerRefusal::None;
        if (auto refusal = headReadable(first); refusal != WorkerRefusal::None)
            return refusal;
        if (auto refusal = secondReadable(second); refusal != WorkerRefusal::None)
            return refusal;
        const auto usedBegin = addressWords.begin();
        const auto usedEnd   = usedBegin + static_cast<std::ptrdiff_t>(addressCount);
        std::sort(usedBegin, usedEnd);
        for (std::size_t i = 0; i < targetCount; ++i)
        {
            const auto target = targets[i];
            if (stackKey && GuestKeysOverlap(target, 4, *stackKey, options.stackBytes))
                return WorkerRefusal::Stack;
            if (GuestKeysOverlap(target, 4, *workerKey, kWorkerSpan))
                return WorkerRefusal::Alias;
            const auto lowest = std::lower_bound(usedBegin, usedEnd, target - 3);
            if (lowest != usedEnd && *lowest <= target + 3)
                return WorkerRefusal::Alias;
        }
        return WorkerRefusal::None;
    };
    // The record words 0x826AB058 reads for each tile: 16 bytes from W + 0x6C + 8, per tile.
    bool       tileBound     = false;
    const auto tilesReadable = [&]
    {
        const auto tiles = read(field(kTileCount));
        if (!tiles)
            return false;
        if (*tiles == 0 || *tiles > 4096)
        {
            tileBound = true;
            return false;
        }
        const std::uint32_t first = field(kRecord) + 8, last = first + 16 * *tiles - 4;
        if (!span(first, 16 * std::uint64_t{ *tiles } - 4 + 4))
        {
            structural = WorkerRefusal::Alias;
            return false;
        }
        for (std::uint32_t at = first; at < last; at += 0x1000)
            if (!read(at))
                return false;
        return read(last).has_value();
    };
    const auto refuseUnread = [&]
    {
        return stop(WorkerWalkEnd::Refused, WorkerRefusal::Unreadable);
    };
    const auto fault = [&]
    {
        return stop(WorkerWalkEnd::Faulted);
    };

    workerKey = span(field(kFlags), kWorkerSpan);
    if (!workerKey)
        return stop(WorkerWalkEnd::Refused, WorkerRefusal::Alias);
    if (options.stackBytes != 0)
    {
        stackKey = span(options.stackLow, options.stackBytes);
        if (!stackKey)
            return stop(WorkerWalkEnd::Refused, WorkerRefusal::Alias);
        if (GuestKeysOverlap(*workerKey, kWorkerSpan, *stackKey, options.stackBytes))
            return stop(WorkerWalkEnd::Refused, WorkerRefusal::Stack);
        for (const auto& [low, bytes] : { std::pair{ options.regions.deviceLow, options.regions.deviceBytes }, std::pair{ options.regions.ringLow, options.regions.ringBytes } })
        {
            if (bytes == 0)
                continue;
            const auto key = span(low, bytes);
            if (!key)
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Alias);
            if (GuestKeysOverlap(*key, bytes, *stackKey, options.stackBytes))
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Stack);
        }
    }

    const auto extentOf = [](std::uint32_t word) -> std::uint32_t
    {
        if (!(word & 0x80000000U))
            return 4;
        switch (word >> 24)
        {
            case 0x80:
                return 4 + kRecordBytes;
            case 0x81:
            case 0x88:
                return 8;
            case 0x89:
                return 12;
            default:
                return 4;
        }
    };

    for (;;)
    {
        const auto head = read(low(c));
        if (!head)
            return refuseUnread();
        const std::uint32_t word = *head;
        seen                     = word;
        const auto extent        = span(low(c), extentOf(word));
        if (!extent)
            return refuseUnread();
        if (stackKey && GuestKeysOverlap(*extent, extentOf(word), *stackKey, options.stackBytes))
            return stop(WorkerWalkEnd::Refused, WorkerRefusal::Stack);
        if (options.outputs && !options.outputs->empty())
        {
            const auto it = options.outputs->lower_bound(*extent - 3);
            if (it != options.outputs->end() && *it < *extent + extentOf(word))
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Alias);
        }
        if (options.maxSteps != 0 && steps >= options.maxSteps)
            return stop(WorkerWalkEnd::Refused, WorkerRefusal::Bound);
        if (options.record)
            options.record->push_back({ low(c), word });
        ++steps;
        if (!(word & 0x80000000U))
            return stop(WorkerWalkEnd::Returned);

        const auto high = word >> 24;
        switch (high)
        {
            case 0x80:
            {
                if (!usable({ low(c) + 4, low(c) + kRecordBytes }, { field(kRecord), field(kRecord) + kRecordBytes - 4, field(kTile), field(kMask), field(kSelected) }) ||
                    !reachable(WorkerCallee::Copy))
                    return refuseUnread();
                const auto source      = span(low(c) + 4, kRecordBytes);
                const auto destination = span(field(kRecord), kRecordBytes);
                if (!source || !destination || GuestKeysOverlap(*source, kRecordBytes, *destination, kRecordBytes))
                    return stop(WorkerWalkEnd::Refused, WorkerRefusal::Alias);
                effects.Dispatch(word);
                // r3 = r30 + 108 and r4 = r31 + 4, both 64-bit; r9 the 0x80 compare value, r10 the word.
                if (!effects.CopyRecord({ c, 0xFFFFFFFF80000000ULL, word, word & 0xFF000000U }, w + kRecord, c + 4, kRecordBytes) || !store(kTile, 0))
                    return fault();
                c += 4 + kRecordBytes;
                if (!store(kMask, 0x7FFFFFFFU) || !store(kSelected, 0xFFFFFFFFU))
                    return fault();
                break;
            }
            case 0x81:
            {
                const auto physical = read(low(c) + 4);
                if (!physical || !reachable(WorkerCallee::Submit))
                    return refuseUnread();
                effects.Dispatch(word);
                if (!effects.Submit({ c, 0xFFFFFFFF81000000ULL, word & 0x00FFFFFFU, *physical }, word & 0x00FFFFFFU, *physical))
                    return fault();
                c += 8;
                break;
            }
            case 0x83:
            {
                if (!usable({ field(kFlags), field(kTile), field(kRecord), field(kMask) }, { field(kSavedBegin), field(kFlags), field(kMask) }) || !reachable(WorkerCallee::Refresh))
                    return refuseUnread();
                effects.Dispatch(word);
                auto       flags = *read(field(kFlags)) | 0x40000000U;
                const auto tile  = *read(field(kTile));
                auto       r10   = tile;
                if (!store(kSavedBegin, low(c)))
                    return fault();
                c += 4;
                if (!store(kFlags, flags))
                    return fault();
                if (tile != 0)
                {
                    const auto record = read(field(kRecord));
                    if (!record)
                        return fault();
                    r10 = *record & 2;
                    if (*record & 2)
                    {
                        flags |= 0x80000000U;
                        if (!store(kFlags, flags))
                            return fault();
                    }
                }
                if (!effects.Refresh({ c, 0xFFFFFFFF83000000ULL, r10, flags }))
                    return fault();
                break;
            }
            case 0x84:
            {
                if (!usable({ field(kFlags), field(kSavedEnd), field(kMask) }, { field(kFlags), field(kMask) }) || !reachable(WorkerCallee::Refresh))
                    return refuseUnread();
                effects.Dispatch(word);
                const auto before = *read(field(kFlags));
                const auto flags  = before & ~0x40000000U;
                c += 4;
                if (!store(kFlags, flags))
                    return fault();
                if (flags & 0x80000000U)
                {
                    const auto next = read(field(kSavedEnd));
                    if (!next)
                        return fault();
                    c = *next;
                }
                else if (!effects.Refresh({ c, 0xFFFFFFFF84000000ULL, 0, (std::uint64_t{ before } << 32) | flags }))
                {
                    return fault();
                }
                break;
            }
            case 0x85:
            {
                if (!usable({ field(kFlags), field(kSavedBegin), field(kMask) }, { field(kSavedEnd), field(kFlags), field(kMask) }) || !reachable(WorkerCallee::Refresh))
                    return refuseUnread();
                effects.Dispatch(word);
                const auto entry = *read(field(kFlags));
                if (!store(kSavedEnd, low(c)))
                    return fault();
                c += 4;
                const auto flags = entry ^ 0x80000000U;
                if (!store(kFlags, flags))
                    return fault();
                if (flags & 0x80000000U)
                {
                    const auto next = read(field(kSavedBegin));
                    if (!next)
                        return fault();
                    c = *next;
                }
                else if (!effects.Refresh({ c, 0xFFFFFFFF85000000ULL, 0, flags }))
                {
                    return fault();
                }
                break;
            }
            case 0x86:
            {
                if (!usable({ field(kFlags), field(kMask) }, { field(kSavedLoop), field(kFlags), field(kMask) }) || !reachable(WorkerCallee::Refresh))
                    return refuseUnread();
                effects.Dispatch(word);
                const auto flags = *read(field(kFlags)) | 0x20000000U;
                if (!store(kSavedLoop, low(c)))
                    return fault();
                c += 4;
                if (!store(kFlags, flags) || !effects.Refresh({ c, 0xFFFFFFFF86000000ULL, word, flags }))
                    return fault();
                break;
            }
            case 0x87:
            {
                if (!usable({ field(kTile), field(kFlags), field(kTileCount), field(kSavedLoop), field(kMask) }, { field(kTile), field(kFlags), field(kMask) }) || !reachable(WorkerCallee::Refresh))
                    return refuseUnread();
                effects.Dispatch(word);
                const auto before = *read(field(kTile));
                const auto tile   = before + 1;
                const auto old    = *read(field(kFlags));
                const auto flags  = old & ~0x20000000U;
                const auto count  = *read(field(kTileCount));
                c += 4;
                if (!store(kTile, tile) || !store(kFlags, flags))
                    return fault();
                if (tile >= count)
                {
                    // r9 the tile count, r10 the flags as a wrapping mask holds them, r11 the 64-bit tile + 1.
                    if (!effects.Refresh({ c, count, (std::uint64_t{ old } << 32) | flags, std::uint64_t{ before } + 1 }))
                        return fault();
                }
                else
                {
                    const auto next = read(field(kSavedLoop));
                    if (!next)
                        return fault();
                    c = *next;
                }
                break;
            }
            case 0x88:
            {
                const auto selector = read(low(c) + 4);
                if (!selector || !usable({ field(kMask) }, { field(kAlternate) }))
                    return refuseUnread();
                effects.Dispatch(word);
                c += 8;
                const auto mask = read(field(kMask));
                if (!mask)
                    return fault();
                if (*mask & *selector)
                {
                    if (!store(kAlternate, low(c)))
                        return fault();
                    c = w + kEmptyList;
                }
                break;
            }
            case 0x89:
            {
                const auto mask = read(field(kMask));
                if (!mask)
                    return refuseUnread();
                const bool note = (*mask & 0x80000000U) != 0;
                if (note)
                {
                    structural        = WorkerRefusal::None;
                    const auto first  = read(low(c) + 4);
                    const auto second = read(low(c) + 8);
                    if (!first || !second || !usable({ field(kRecord), field(kRecord) + kRecordBytes - 4 }, {}) || !tilesReadable() || !reachable(WorkerCallee::Range))
                        return tileBound ? stop(WorkerWalkEnd::Refused, WorkerRefusal::Bound) : stop(WorkerWalkEnd::Refused, unreadCause());
                    if (const auto refusal = rangeRefusal(*first, *second); refusal != WorkerRefusal::None)
                        return stop(WorkerWalkEnd::Refused, refusal);
                    if (options.outputs)
                    {
                        if (options.outputs->size() + targetCount > (1U << 16))
                            return stop(WorkerWalkEnd::Refused, WorkerRefusal::Bound);
                        options.outputs->insert(targets.begin(), targets.begin() + static_cast<std::ptrdiff_t>(targetCount));
                    }
                }
                effects.Dispatch(word);
                if (note)
                {
                    const auto second = read(low(c) + 8);
                    const auto first  = read(low(c) + 4);
                    if (!second || !first || !effects.NoteRange({ c, 0xFFFFFFFF89000000ULL, word, 0x80000000U }, w + kRecord, *first, *second))
                        return fault();
                }
                c += 12;
                break;
            }
            case 0x82:
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Token82);
            case 0x8A:
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Token8A);
            case 0x8B:
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Token8B);
            case 0x8C:
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Token8C);
            case 0x8D:
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Token8D);
            case 0x8E:
                return stop(WorkerWalkEnd::Refused, WorkerRefusal::Token8E);
            default:
            {
                effects.Dispatch(word);
                if (word == 0xC0000000U)
                    return stop(WorkerWalkEnd::Returned);
                effects.Link(word);
                c = std::uint64_t{ word } + 4;
                break;
            }
        }
    }
}

namespace
{

class OverlayMemory final : public IRingStubMemory
{
public:
    explicit OverlayMemory(IRingStubMemory& underlying)
    : base(underlying)
    {
    }

    std::optional<std::uint32_t> Read32(std::uint32_t address) override
    {
        const auto live = base.Read32(address);
        const auto key  = GuestSpanKey(address, 4);
        if (!live || !key || straddles(*key))
            return std::nullopt;
        const auto it = words.find(*key);
        return it != words.end() ? std::optional<std::uint32_t>(it->second) : live;
    }

    std::optional<std::uint8_t> Read8(std::uint32_t address) override
    {
        return base.Read8(address);
    }

    bool Write32(std::uint32_t address, std::uint32_t value) override
    {
        const auto key = GuestSpanKey(address, 4);
        if (!key || straddles(*key) || !base.Writable32(address) || !base.Read32(address))
            return false;
        words[*key] = value;
        return true;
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
        return base.Physical(address);
    }

    bool Writable32(std::uint32_t address) override
    {
        return base.Writable32(address);
    }

private:
    bool straddles(std::uint64_t key) const
    {
        for (std::uint32_t distance = 1; distance < 4; ++distance)
            if (words.contains(key - distance) || words.contains(key + distance))
                return true;
        return false;
    }

    IRingStubMemory&                                 base;
    std::unordered_map<std::uint64_t, std::uint32_t> words;
};

class PrescanEffects final : public IWorkerTokenEffects
{
public:
    PrescanEffects(IWorkerTokenEffects& stack, IRingStubMemory& overlayMemory, std::uint64_t worker)
    : reachable(stack)
    , memory(overlayMemory)
    , w(static_cast<std::uint32_t>(worker))
    {
    }

    void Dispatch(std::uint32_t) override
    {
    }

    void Link(std::uint32_t) override
    {
    }

    bool Reachable(WorkerCallee callee) override
    {
        return reachable.Reachable(callee);
    }

    std::uint32_t Unreachable() const override
    {
        return reachable.Unreachable();
    }

    bool Submit(const WorkerLive&, std::uint32_t, std::uint32_t) override
    {
        return true;
    }

    bool CopyRecord(const WorkerLive&, std::uint64_t destinationAddress, std::uint64_t sourceAddress, std::uint32_t bytes) override
    {
        const auto destination = static_cast<std::uint32_t>(destinationAddress);
        const auto source      = static_cast<std::uint32_t>(sourceAddress);
        if (((destination | source | bytes) & 3U) != 0)
        {
            unmodelled = true;
            return false;
        }
        for (std::uint32_t offset = 0; offset < bytes; offset += 4)
        {
            const auto value = memory.Read32(source + offset);
            if (!value || !memory.Write32(destination + offset, *value))
                return false;
        }
        return true;
    }

    bool Refresh(const WorkerLive&) override
    {
        using namespace worker_layout;
        const auto flags = memory.Read32(w + kFlags);
        const auto tile  = memory.Read32(w + kTile);
        if (!flags || !tile)
            return false;
        // 0x826AAFF0, on the low words.
        const std::uint32_t f = *flags;
        std::uint32_t       mask;
        if (f & 0x80000000U)
            mask = 0x2AAAAAAA;
        else if (f & 0x40000000U)
            mask = 0x15555555;
        else
            mask = 0xFFFFFFFF;
        if (f & 0x20000000U)
        {
            const std::uint32_t shift = *tile << 1;
            mask &= (shift & 0x20U) ? 0U : (3U << (shift & 0x1FU));
            if (*tile == 0 && !(f & 0x80000000U))
                mask |= 0x80000000U;
        }
        return memory.Write32(w + kMask, mask);
    }

    bool NoteRange(const WorkerLive&, std::uint64_t, std::uint32_t, std::uint32_t) override
    {
        return true;
    }

    bool unmodelled = false;

private:
    IWorkerTokenEffects& reachable;
    IRingStubMemory&     memory;
    std::uint32_t        w;
};

} // namespace

WorkerWalk PrescanWorkerTokens(IRingStubMemory& memory, IWorkerTokenEffects& reachable, std::uint64_t w, std::uint64_t cursor, std::uint32_t maxSteps, std::vector<WorkerStep>* steps, std::uint32_t stackLow, std::uint32_t stackBytes, const WorkerRegions& regions)
{
    OverlayMemory     overlay(memory);
    PrescanEffects    effects(reachable, overlay, w);
    WorkerWalkOptions options;
    options.record     = steps;
    options.maxSteps   = maxSteps;
    options.stackLow   = stackLow;
    options.stackBytes = stackBytes;
    options.regions    = regions;
    std::set<std::uint64_t> outputs;
    options.outputs = &outputs;
    if (steps)
        steps->clear();
    auto walk = WalkWorkerTokens(overlay, effects, w, cursor, options);
    if (effects.unmodelled)
    {
        walk.end     = WorkerWalkEnd::Refused;
        walk.refusal = WorkerRefusal::Unmodelled;
    }
    else if (walk.end == WorkerWalkEnd::Faulted)
    {
        walk.end     = WorkerWalkEnd::Refused;
        walk.refusal = WorkerRefusal::Unreadable;
    }
    return walk;
}

PublishTail StorePublishTail(IRingStubMemory& memory, std::uint32_t g, std::uint64_t branchReturn)
{
    const auto limit = memory.Read32(g + kCursorLimit);
    if (!limit)
        return PublishTail::Failed;
    const auto aligned = static_cast<std::uint32_t>(branchReturn + 0x1F) & 0xFFFFFFE0U;
    if (aligned <= *limit)
        return memory.Write32(g + kTailStart, aligned) && memory.Write32(g + kCursor, aligned - 4) ? PublishTail::Stored : PublishTail::Failed;
    return memory.Write32(g + kCursor, static_cast<std::uint32_t>(branchReturn - 4)) ? PublishTail::Rollover : PublishTail::Failed;
}

RingConsumeRefusal PlanSubmitConsume(IRingStubMemory& memory, std::uint32_t g, std::uint32_t p, std::uint32_t list, std::uint32_t entryPending)
{
    if (!memory.Writable32(g + kWorkerPending))
        return RingConsumeRefusal::PendingUnwritable;
    if (entryPending == 0)
        return RingConsumeRefusal::None;
    if (!memory.Writable32(g + kSubmitLock))
        return RingConsumeRefusal::LockStorage;
    if (p > 0xFFFFFFFFU - 0x10)
        return RingConsumeRefusal::TokenWrap;
    for (const std::uint32_t offset : { 0x4U, 0x8U, 0xCU })
        if (!memory.Writable32(p + offset))
            return RingConsumeRefusal::TokenStorage;
    const auto tail = memory.Read32(list + 8);
    if (!tail || !memory.Writable32(list + 4) || !memory.Writable32(list + 8) || !memory.Writable32(p) || !memory.Writable32(*tail))
        return RingConsumeRefusal::ListLink;
    return RingConsumeRefusal::None;
}

std::optional<std::uint32_t> StorePendingAdd(IRingStubMemory& memory, std::uint32_t g, std::uint32_t add)
{
    const auto pending = memory.Read32(g + kWorkerPending);
    if (!pending)
        return std::nullopt;
    const auto stored = *pending + add;
    if (!memory.Write32(g + kWorkerPending, stored))
        return std::nullopt;
    return stored;
}

bool StoreDeferredToken(IRingStubMemory& memory, std::uint32_t p, std::uint32_t physical, std::uint32_t dwords)
{
    return memory.Write32(p + 4, dwords | 0x81000000U) && memory.Write32(p + 8, physical) && memory.Write32(p + 0xC, 0xC0000000U);
}

bool FenceRunsInCpuMode(IRingStubMemory& memory, std::uint32_t g)
{
    const auto sink = memory.Read32(g + kCpuFenceSink);
    const auto high = memory.Read8(g + kModeHigh);
    return sink && high && *sink == 0 && (*high & kModeCpuFence) != 0;
}

namespace
{

constexpr std::size_t   kWaitSlots         = 64;
constexpr std::uint64_t kClaiming          = ~std::uint64_t{ 0 };
constexpr unsigned      kInvariantExamples = 4;

struct WaitSlot
{
    std::atomic<std::uint64_t> start{ 0 }; // zero when free
    std::atomic<std::uint32_t> kind{ 0 }, device{ 0 }, caller{ 0 }, thread{ 0 }, requested{ 0 }, generation{ 0 };
    // (incarnation << 1) | reported: a claim to report succeeds only for the incarnation it read.
    std::atomic<std::uint64_t> state{ 0 };
};

struct RetiredRecord
{
    RetiredWait   wait;
    std::uint32_t generation = 0, slot = 0;
    std::uint64_t start = 0, retiredAt = 0;
};

struct WaitCounters
{
    std::atomic<std::uint64_t> calls{ 0 }, totalUs{ 0 }, maxUs{ 0 };
    std::atomic<std::int64_t>  active{ 0 };
};

std::atomic<std::uint64_t>                                       consumeFaults{ 0 }, consumeCpuFences{ 0 }, consumeRecordings{ 0 };
std::array<std::atomic<std::uint64_t>, kRingConsumeRefusalCount> publishRefusals{}, submitRefusals{};
std::atomic<std::uint64_t>                                       fenceWatchdogs{ 0 }, drainWatchdogs{ 0 };
std::atomic<std::uint64_t>                                       completionWakesNotified{ 0 }, completionWakesTimedOut{ 0 };
std::atomic<bool>                                                retiredOpenCall{ false }, retiredOpenWait{ false };
std::atomic<void (*)(std::size_t)>                               pollClaimHook{ nullptr };
std::array<std::atomic<std::uint64_t>, kRingInvariants>          invariantCounts{};
std::array<std::atomic<unsigned>, kRingInvariants>               invariantExamples{};
std::array<WaitCounters, kRingWaitKinds>                         waitCounters;
std::array<WaitSlot, kWaitSlots>                                 waitSlots;
// Guards the retired records; the same-generation path never takes it.
std::mutex                                     retireMutex;
std::array<RetiredRecord, kRetiredWaitRecords> retiredRecords;
std::size_t                                    retiredCount    = 0;
std::uint64_t                                  retiredOverflow = 0;
std::atomic<void (*)(int)>                     retireHook{ nullptr };
std::atomic<std::int64_t>                      activeConsumeCalls{ 0 };
std::atomic<std::uint32_t>                     monitorGeneration{ 1 };
std::atomic<RingConsumeClock>                  consumeClock{ nullptr };
constexpr std::uint64_t                        kFenceWindowKeepNs = 100'000;

using Counter = std::atomic<std::uint64_t>;

Counter                                          fenceNewest{ 0 }, fenceOlder{ 0 }, fenceBehind{ 0 }, fenceBehindMax{ 0 };
std::array<Counter, kFenceWaitCallers>           fenceCalls{}, fenceTotalUs{};
std::array<Counter, 3>                           fenceBands{};
std::atomic<std::int64_t>                        fenceWaitsOpen{ 0 };
Counter                                          fenceSpans{ 0 }, fenceSpansWithoutDraws{ 0 }, fenceSpansUnstamped{ 0 }, fenceSpanTotalNs{ 0 }, fenceSpanPollBracketNs{ 0 };
std::array<Counter, kFenceLegs>                  fenceLegNs{};
std::array<std::array<Counter, kFenceBlocks>, 2> fenceBlockPasses{}, fenceBlockNs{};
Counter                                          fencePumpBusyNs{ 0 };
std::mutex                                       consumeReportMutex;
RingConsumeCounts                                pendingConsumeReport;
std::mutex                                       faultStepMutex;
std::vector<std::string>                         faultSteps;

std::uint64_t consumeNowUs() noexcept
{
    if (const auto clock = consumeClock.load(std::memory_order_relaxed))
        return std::max<std::uint64_t>(clock(), 1);
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) + 1;
}

// A host thread token: looking up the guest thread would add work to every wait.
std::uint32_t threadToken() noexcept
{
#ifdef _WIN32
    return static_cast<std::uint32_t>(GetCurrentThreadId());
#else
    return static_cast<std::uint32_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
}

void noteRetiredWait(const RingWaitReport& wait, std::uint32_t slot, std::uint64_t start, std::uint64_t now) noexcept
{
    if (retiredCount >= kRetiredWaitRecords)
    {
        ++retiredOverflow;
        return;
    }
    auto& record      = retiredRecords[retiredCount++];
    record            = {};
    record.wait       = { wait.kind, wait.device, wait.caller, wait.thread, wait.requested, wait.elapsedUs, 0, false };
    record.generation = wait.generation;
    record.slot       = slot;
    record.start      = start;
    record.retiredAt  = now;
}

void noteRetiredWaitEnded(std::uint32_t generation, int slot, std::uint64_t start, std::uint64_t end) noexcept
{
    if (slot < 0)
        return;
    std::lock_guard lock(retireMutex);
    for (std::size_t i = 0; i < retiredCount; ++i)
    {
        auto& record = retiredRecords[i];
        if (record.generation != generation || record.slot != static_cast<std::uint32_t>(slot) || record.start != start)
            continue;
        record.wait.completed        = true;
        record.wait.completedAfterUs = end > record.retiredAt ? end - record.retiredAt : 0;
        return;
    }
}

} // namespace

void SetRingConsumeClock(RingConsumeClock clock) noexcept
{
    consumeClock.store(clock, std::memory_order_relaxed);
}

void NoteRingInvariant(RingInvariant field, std::uint32_t g, std::uint64_t first, std::uint64_t second) noexcept
{
    const auto index = static_cast<std::size_t>(field);
    if (index >= kRingInvariants)
        return;
    invariantCounts[index].fetch_add(1, std::memory_order_relaxed);
    if (invariantExamples[index].fetch_add(1, std::memory_order_relaxed) >= kInvariantExamples)
        return;
    try
    {
        REXLOG_WARN("native_ring_consume: entry invariant {} violated on device {:08X}: {:#x} {:#x}", kRingInvariantNames[index], g, first, second);
    }
    catch (...)
    {
    }
}

namespace
{

unsigned checkFenceAndPending(IRingStubMemory& memory, std::uint32_t g) noexcept
{
    unsigned   violations = 0;
    const auto fence      = memory.Read32(g + kNextFence);
    if (!fence || (*fence & 1) == 0)
    {
        NoteRingInvariant(RingInvariant::FenceParity, g, fence.value_or(0));
        ++violations;
    }
    if (!memory.Read32(g + kWorkerPending))
    {
        NoteRingInvariant(RingInvariant::PendingUnreadable, g, g + kWorkerPending);
        ++violations;
    }
    return violations;
}

} // namespace

unsigned CheckPublishEntry(IRingStubMemory& memory, std::uint32_t g, const PublishConsumePlan& plan) noexcept
{
    unsigned violations = 0;
    if (plan.start > plan.next)
    {
        NoteRingInvariant(RingInvariant::CursorOrder, g, plan.cursor, plan.start);
        ++violations;
    }
    // The command buffer lies below the hard limit G+0x34 (zero before the device sets it), in the
    // allocation holding the limit's last dword. Helper 0x8269C7A8 admits C + 4 * words == G+0x34.
    const auto hard = memory.Read32(g + kHardLimit);
    const auto past = [&](std::uint64_t end)
    {
        return hard && *hard != 0 && end > *hard;
    };
    std::optional<RingAllocation> buffer;
    if (hard && *hard >= 4)
        buffer = memory.Allocation(*hard - 4);
    const auto outside = [&](std::uint32_t address)
    {
        return buffer && (address < buffer->base || address - buffer->base >= buffer->size);
    };
    if (!memory.Physical(plan.cursor) || past(plan.next - 4) || outside(plan.cursor))
    {
        NoteRingInvariant(RingInvariant::CursorExtent, g, plan.cursor, hard.value_or(0));
        ++violations;
    }
    if (!memory.Physical(plan.start) || past(plan.start) || outside(plan.start))
    {
        NoteRingInvariant(RingInvariant::StartExtent, g, plan.start, hard.value_or(0));
        ++violations;
    }
    violations += checkFenceAndPending(memory, g);
    if (plan.branch == PublishBranch::Tiling && plan.count != 0 && !plan.growth && std::uint64_t{ plan.listEnd } + 8 > plan.listLimit)
    {
        NoteRingInvariant(RingInvariant::ListCapacity, g, plan.listEnd, plan.listLimit);
        ++violations;
    }
    return violations;
}

unsigned CheckSubmitEntry(IRingStubMemory& memory, std::uint32_t g) noexcept
{
    return checkFenceAndPending(memory, g);
}

RingWaitScope::RingWaitScope(RingWaitKind kind, std::uint32_t device, std::uint64_t caller, std::uint32_t requested) noexcept
: kind_(kind)
{
#if REREVVED_DEVELOPER
    if (kind == RingWaitKind::Fence)
    {
        fence_       = true;
        fenceCaller_ = static_cast<std::uint8_t>(ClassifyFenceWaitCaller(caller));
        fenceStart_  = consumeNowUs();
        fenceWindow_ = diagnostics::fenceWaitWindows.Begin(diagnostics::WaitWindows::Now());
        fenceWaitsOpen.fetch_add(1, std::memory_order_relaxed);
    }
#endif
    if (!RingConsumePublishRequested())
        return;
    counted_    = true;
    generation_ = monitorGeneration.load(std::memory_order_acquire);
    start_      = consumeNowUs();
    waitCounters[static_cast<std::size_t>(kind)].active.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kWaitSlots; ++i)
    {
        auto&         slot     = waitSlots[i];
        std::uint64_t expected = 0;
        if (!slot.start.compare_exchange_strong(expected, kClaiming, std::memory_order_acquire, std::memory_order_relaxed))
            continue;
        // The new incarnation first; the field stores release, so a reader that sees any new field also
        // sees the new state.
        slot.state.store(((slot.state.load(std::memory_order_relaxed) >> 1) + 1) << 1, std::memory_order_release);
        slot.kind.store(static_cast<std::uint32_t>(kind), std::memory_order_release);
        slot.device.store(device, std::memory_order_release);
        slot.caller.store(static_cast<std::uint32_t>(caller), std::memory_order_release);
        slot.thread.store(threadToken(), std::memory_order_release);
        slot.requested.store(requested, std::memory_order_release);
        slot.generation.store(generation_, std::memory_order_release);
        slot.start.store(start_, std::memory_order_release);
        slot_ = static_cast<int>(i);
        break;
    }
}

RingWaitScope::~RingWaitScope()
{
#if REREVVED_DEVELOPER
    if (fence_)
    {
        const auto end      = consumeNowUs();
        const auto duration = end > fenceStart_ ? end - fenceStart_ : 0;
        diagnostics::fenceWaitWindows.End(fenceWindow_, diagnostics::WaitWindows::Now(), kFenceWindowKeepNs);
        fenceWaitsOpen.fetch_sub(1, std::memory_order_relaxed);
        fenceCalls[fenceCaller_].fetch_add(1, std::memory_order_relaxed);
        fenceTotalUs[fenceCaller_].fetch_add(duration, std::memory_order_relaxed);
        fenceBands[duration < 1000 ? 0 : duration < 4000 ? 1
                                                         : 2]
            .fetch_add(1, std::memory_order_relaxed);
    }
#endif
    if (!counted_)
        return;
    const auto end      = consumeNowUs();
    const auto duration = end > start_ ? end - start_ : 0;
    auto&      counters = waitCounters[static_cast<std::size_t>(kind_)];
    counters.calls.fetch_add(1, std::memory_order_relaxed);
    counters.totalUs.fetch_add(duration, std::memory_order_relaxed);
    auto seen = counters.maxUs.load(std::memory_order_relaxed);
    while (seen < duration && !counters.maxUs.compare_exchange_weak(seen, duration, std::memory_order_relaxed))
    {
    }
    if (generation_ != monitorGeneration.load(std::memory_order_acquire))
    {
        noteRetiredWaitEnded(generation_, slot_, start_, end);
        return;
    }
    counters.active.fetch_sub(1, std::memory_order_relaxed);
    if (slot_ >= 0)
        waitSlots[static_cast<std::size_t>(slot_)].start.store(0, std::memory_order_release);
}

std::vector<RingWaitReport> PollRingWaits(std::uint64_t thresholdUs) noexcept
{
    std::vector<RingWaitReport> reports;
    try
    {
        const auto now = consumeNowUs();
        for (auto& slot : waitSlots)
        {
            const auto started = slot.start.load(std::memory_order_acquire);
            if (started == 0 || started == kClaiming)
                continue;
            const auto     seen = slot.state.load(std::memory_order_acquire);
            RingWaitReport report;
            const auto     kind = slot.kind.load(std::memory_order_acquire);
            report.generation   = slot.generation.load(std::memory_order_acquire);
            report.device       = slot.device.load(std::memory_order_acquire);
            report.caller       = slot.caller.load(std::memory_order_acquire);
            report.thread       = slot.thread.load(std::memory_order_acquire);
            report.requested    = slot.requested.load(std::memory_order_acquire);
            if (slot.start.load(std::memory_order_acquire) != started || slot.state.load(std::memory_order_acquire) != seen || (seen & 1) != 0 || report.generation != monitorGeneration.load(std::memory_order_acquire))
                continue;
            if (kind != static_cast<std::uint32_t>(RingWaitKind::Fence) && kind != static_cast<std::uint32_t>(RingWaitKind::Drain))
                continue;
            report.kind      = static_cast<RingWaitKind>(kind);
            report.elapsedUs = now > started ? now - started : 0;
            if (report.elapsedUs < thresholdUs)
                continue;
            if (const auto hook = pollClaimHook.load(std::memory_order_relaxed))
                hook(static_cast<std::size_t>(&slot - waitSlots.data()));
            auto expected = seen;
            if (!slot.state.compare_exchange_strong(expected, seen | 1, std::memory_order_acq_rel, std::memory_order_acquire))
                continue;
            (report.kind == RingWaitKind::Fence ? fenceWatchdogs : drainWatchdogs).fetch_add(1, std::memory_order_relaxed);
            reports.push_back(report);
        }
    }
    catch (...)
    {
    }
    return reports;
}

namespace
{

// Best-effort copy of the slots that look open, taken before the reset. A wait that starts or ends
// meanwhile may be missing, counted as overflow or shown as not completed.
void recordOpenWaits(std::uint32_t retiring, std::int64_t open) noexcept
{
    const auto   now  = consumeNowUs();
    std::int64_t seen = 0;
    for (auto& slot : waitSlots)
    {
        const auto started = slot.start.load(std::memory_order_acquire);
        if (started == 0 || started == kClaiming)
            continue;
        RingWaitReport wait, again;
        std::uint32_t  kind = 0, kindAgain = 0;
        const auto     read = [&](RingWaitReport& into, std::uint32_t& kindInto)
        {
            kindInto        = slot.kind.load(std::memory_order_acquire);
            into.generation = slot.generation.load(std::memory_order_acquire);
            into.device     = slot.device.load(std::memory_order_acquire);
            into.caller     = slot.caller.load(std::memory_order_acquire);
            into.thread     = slot.thread.load(std::memory_order_acquire);
            into.requested  = slot.requested.load(std::memory_order_acquire);
        };
        read(wait, kind);
        if (wait.generation != retiring)
            continue;
        ++seen;
        read(again, kindAgain);
        if (slot.start.load(std::memory_order_acquire) != started || kind != kindAgain || kind >= kRingWaitKinds || wait.generation != again.generation || wait.device != again.device || wait.caller != again.caller ||
            wait.thread != again.thread || wait.requested != again.requested)
        {
            ++retiredOverflow;
            continue;
        }
        wait.kind      = static_cast<RingWaitKind>(kind);
        wait.elapsedUs = now > started ? now - started : 0;
        noteRetiredWait(wait, static_cast<std::uint32_t>(&slot - waitSlots.data()), started, now);
    }
    if (open > seen)
        retiredOverflow += static_cast<std::uint64_t>(open - seen);
}

void resetMonitor(std::int64_t open) noexcept
{
    const auto retiring = monitorGeneration.fetch_add(1, std::memory_order_acq_rel);
    if (const auto hook = retireHook.load(std::memory_order_relaxed))
        hook(0);
    recordOpenWaits(retiring, open);
    if (const auto hook = retireHook.load(std::memory_order_relaxed))
        hook(1);
    for (auto& slot : waitSlots)
        slot.start.store(0, std::memory_order_release);
    for (auto& counters : waitCounters)
        counters.active.store(0, std::memory_order_relaxed);
}

} // namespace

void RetireRingConsumeMonitor() noexcept
{
    // The flags, records and generation change are one step against the final take and against a scope
    // ending in the new generation.
    std::lock_guard lock(retireMutex);
    if (activeConsumeCalls.load(std::memory_order_relaxed) > 0)
        retiredOpenCall.store(true, std::memory_order_relaxed);
    std::int64_t open = 0;
    for (const auto& counters : waitCounters)
        if (const auto active = counters.active.load(std::memory_order_relaxed); active > 0)
        {
            retiredOpenWait.store(true, std::memory_order_relaxed);
            open += active;
        }
    resetMonitor(open);
}

void SetRingRetireHookForTesting(void (*hook)(int point)) noexcept
{
    retireHook.store(hook, std::memory_order_relaxed);
}

void SetRingPollClaimHookForTesting(void (*hook)(std::size_t slot)) noexcept
{
    pollClaimHook.store(hook, std::memory_order_relaxed);
}

RingConsumeCall::RingConsumeCall() noexcept
{
    activeConsumeCalls.fetch_add(1, std::memory_order_relaxed);
}

RingConsumeCall::~RingConsumeCall()
{
    activeConsumeCalls.fetch_sub(1, std::memory_order_relaxed);
}

void CountRingConsumeFault(std::string_view step) noexcept
{
    consumeFaults.fetch_add(1, std::memory_order_relaxed);
    try
    {
        std::lock_guard lock(faultStepMutex);
        if (faultSteps.size() >= 32 || std::find(faultSteps.begin(), faultSteps.end(), step) != faultSteps.end())
            return;
        faultSteps.emplace_back(step);
        REXLOG_ERROR("native_ring_consume: a consumed call failed at {}", step);
    }
    catch (...)
    {
    }
}

void CountRingConsumeCpuFence() noexcept
{
    consumeCpuFences.fetch_add(1, std::memory_order_relaxed);
}

void CountRingConsumeRecording() noexcept
{
    consumeRecordings.fetch_add(1, std::memory_order_relaxed);
}

void CountRingConsumeRefusal(bool publish, RingConsumeRefusal refusal) noexcept
{
    (publish ? publishRefusals : submitRefusals)[static_cast<std::size_t>(refusal)].fetch_add(1, std::memory_order_relaxed);
}

void CountCompletionWake(bool notified) noexcept
{
    if (!RingConsumeCvar())
        return;
    (notified ? completionWakesNotified : completionWakesTimedOut).fetch_add(1, std::memory_order_relaxed);
}

void CountFenceWaitTarget(std::uint64_t fencesBehind) noexcept
{
    if (!fencesBehind)
    {
        fenceNewest.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    fenceOlder.fetch_add(1, std::memory_order_relaxed);
    fenceBehind.fetch_add(fencesBehind, std::memory_order_relaxed);
    auto seen = fenceBehindMax.load(std::memory_order_relaxed);
    while (seen < fencesBehind && !fenceBehindMax.compare_exchange_weak(seen, fencesBehind, std::memory_order_relaxed))
    {
    }
}

bool FenceWaitOpen() noexcept
{
    return fenceWaitsOpen.load(std::memory_order_relaxed) > 0;
}

std::uint64_t FenceWaitOverlap(std::uint64_t from, std::uint64_t to) noexcept
{
    return diagnostics::fenceWaitWindows.Overlap(from, to);
}

void CountFenceSpan(const FenceSpanLegs& legs) noexcept
{
    fenceSpans.fetch_add(1, std::memory_order_relaxed);
    if (!legs.draws)
        fenceSpansWithoutDraws.fetch_add(1, std::memory_order_relaxed);
    else if (!legs.stamped)
        fenceSpansUnstamped.fetch_add(1, std::memory_order_relaxed);
    fenceSpanTotalNs.fetch_add(legs.total, std::memory_order_relaxed);
    fenceSpanPollBracketNs.fetch_add(legs.pollBracket, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kFenceLegs; ++i)
        fenceLegNs[i].fetch_add(legs.legs[i], std::memory_order_relaxed);
}

void CountFenceBlock(FenceBlock reason, bool earlier, bool open) noexcept
{
    if (open)
        fenceBlockPasses[earlier ? 1 : 0][static_cast<std::size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
}

void CountFenceSleep(FenceBlock reason, bool earlier, std::uint64_t waitNs) noexcept
{
    if (waitNs)
        fenceBlockNs[earlier ? 1 : 0][static_cast<std::size_t>(reason)].fetch_add(waitNs, std::memory_order_relaxed);
}

void CountFencePumpBusy(std::uint64_t waitNs) noexcept
{
    if (waitNs)
        fencePumpBusyNs.fetch_add(waitNs, std::memory_order_relaxed);
}

FenceWaitCounts TakeFenceWaitCounts() noexcept
{
    FenceWaitCounts out;
    const auto      take = [](Counter& counter)
    {
        return counter.exchange(0, std::memory_order_relaxed);
    };
    for (std::size_t i = 0; i < kFenceWaitCallers; ++i)
    {
        out.calls[i]   = take(fenceCalls[i]);
        out.totalUs[i] = take(fenceTotalUs[i]);
    }
    for (std::size_t i = 0; i < out.bands.size(); ++i)
        out.bands[i] = take(fenceBands[i]);
    out.newest            = take(fenceNewest);
    out.older             = take(fenceOlder);
    out.behind            = take(fenceBehind);
    out.behindMax         = take(fenceBehindMax);
    out.spans             = take(fenceSpans);
    out.spansWithoutDraws = take(fenceSpansWithoutDraws);
    out.spansUnstamped    = take(fenceSpansUnstamped);
    out.spanTotalNs       = take(fenceSpanTotalNs);
    out.spanPollBracketNs = take(fenceSpanPollBracketNs);
    for (std::size_t i = 0; i < kFenceLegs; ++i)
        out.legNs[i] = take(fenceLegNs[i]);
    for (std::size_t owner = 0; owner < 2; ++owner)
        for (std::size_t i = 0; i < kFenceBlocks; ++i)
        {
            out.blockPasses[owner][i] = take(fenceBlockPasses[owner][i]);
            out.blockNs[owner][i]     = take(fenceBlockNs[owner][i]);
        }
    out.pumpBusyNs  = take(fencePumpBusyNs);
    out.windowDrops = diagnostics::fenceWaitWindows.TakeDrops();
    return out;
}

std::uint64_t PeekFenceWaitUs() noexcept
{
    std::uint64_t total = 0;
    for (const auto& counter : fenceTotalUs)
        total += counter.load(std::memory_order_relaxed);
    return total;
}

std::string FormatFenceWaitCounts(const FenceWaitCounts& counts)
{
    std::string fields;
    const auto  ms = [](std::uint64_t ns)
    {
        return static_cast<double>(ns) / 1e6;
    };
    for (std::size_t i = 0; i < kFenceWaitCallers; ++i)
        if (counts.calls[i])
            fields += std::format(" fence_wait_{}_calls={} fence_wait_{}_ms={:.1f}", kFenceWaitCallerNames[i], counts.calls[i], kFenceWaitCallerNames[i], static_cast<double>(counts.totalUs[i]) / 1e3);
    if (counts.bands[0] || counts.bands[1] || counts.bands[2])
        fields += std::format(" fence_wait_lt1ms={} fence_wait_1to4ms={} fence_wait_ge4ms={}", counts.bands[0], counts.bands[1], counts.bands[2]);
    if (counts.newest || counts.older)
        fields += std::format(" fence_wait_newest={} fence_wait_older={} fence_wait_behind={} fence_wait_behind_max={}", counts.newest, counts.older, counts.behind, counts.behindMax);
    if (counts.spans)
    {
        fields += std::format(" fence_span_count={} fence_span_nodraws={} fence_span_unstamped={} fence_span_total_ms={:.1f} fence_span_poll_bracket_ms={:.1f}",
                              counts.spans,
                              counts.spansWithoutDraws,
                              counts.spansUnstamped,
                              ms(counts.spanTotalNs),
                              ms(counts.spanPollBracketNs));
        for (std::size_t i = 0; i < kFenceLegs; ++i)
            fields += std::format(" fence_span_{}_ms={:.1f}", kFenceLegNames[i], ms(counts.legNs[i]));
    }
    for (std::size_t owner = 0; owner < 2; ++owner)
        for (std::size_t i = 0; i < kFenceBlocks; ++i)
            if (counts.blockPasses[owner][i] || counts.blockNs[owner][i])
                fields += std::format(" fence_block_{}_{}={} fence_block_{}_{}_ms={:.1f}", owner ? "earlier" : "own", kFenceBlockNames[i], counts.blockPasses[owner][i], owner ? "earlier" : "own", kFenceBlockNames[i], ms(counts.blockNs[owner][i]));
    if (counts.pumpBusyNs)
        fields += std::format(" fence_pump_busy_ms={:.1f}", ms(counts.pumpBusyNs));
    if (counts.windowDrops)
        fields += std::format(" fence_window_drops={}", counts.windowDrops);
    return fields;
}

RingConsumeCounts TakeRingConsumeCounts(bool final) noexcept
{
    RingConsumeCounts out;
    for (std::size_t i = 0; i < kRingConsumeRefusalCount; ++i)
    {
        out.publishRefusal[i] = publishRefusals[i].exchange(0, std::memory_order_relaxed);
        out.submitRefusal[i]  = submitRefusals[i].exchange(0, std::memory_order_relaxed);
    }
    out.fault                   = consumeFaults.exchange(0, std::memory_order_relaxed);
    out.publishOriginalCpuFence = consumeCpuFences.exchange(0, std::memory_order_relaxed);
    out.recordingOriginal       = consumeRecordings.exchange(0, std::memory_order_relaxed);
    out.watchdogFence           = fenceWatchdogs.exchange(0, std::memory_order_relaxed);
    out.completionWakeNotified  = completionWakesNotified.exchange(0, std::memory_order_relaxed);
    out.completionWakeTimedOut  = completionWakesTimedOut.exchange(0, std::memory_order_relaxed);
    out.watchdogDrain           = drainWatchdogs.exchange(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kRingInvariants; ++i)
        out.invariant[i] = invariantCounts[i].exchange(0, std::memory_order_relaxed);
    bool waiting = false;
    for (std::size_t i = 0; i < kRingWaitKinds; ++i)
    {
        out.wait[i].calls   = waitCounters[i].calls.exchange(0, std::memory_order_relaxed);
        out.wait[i].totalUs = waitCounters[i].totalUs.exchange(0, std::memory_order_relaxed);
        out.wait[i].maxUs   = waitCounters[i].maxUs.exchange(0, std::memory_order_relaxed);
        const auto active   = waitCounters[i].active.load(std::memory_order_relaxed);
        out.wait[i].active  = active > 0 ? static_cast<std::uint64_t>(active) : 0;
        waiting             = waiting || active > 0;
    }
    if (final)
    {
        std::lock_guard lock(retireMutex);
        out.finalRetiredCall = retiredOpenCall.exchange(false, std::memory_order_relaxed);
        out.finalRetiredWait = retiredOpenWait.exchange(false, std::memory_order_relaxed);
        out.finalActiveCall  = activeConsumeCalls.load(std::memory_order_relaxed) > 0;
        for (std::size_t i = 0; i < retiredCount; ++i)
            out.retiredWait[out.retiredWaitCount++] = retiredRecords[i].wait;
        retiredCount            = 0;
        out.retiredWaitOverflow = std::exchange(retiredOverflow, 0);
        if (waiting || out.finalRetiredCall || out.finalRetiredWait || out.finalActiveCall)
            out.finalIncomplete = 1;
    }
    return out;
}

void MergeRingConsumeCounts(RingConsumeCounts& into, const RingConsumeCounts& from) noexcept
{
    into.fault += from.fault;
    into.publishOriginalCpuFence += from.publishOriginalCpuFence;
    into.recordingOriginal += from.recordingOriginal;
    into.watchdogFence += from.watchdogFence;
    into.completionWakeNotified += from.completionWakeNotified;
    into.completionWakeTimedOut += from.completionWakeTimedOut;
    into.watchdogDrain += from.watchdogDrain;
    into.finalIncomplete  = into.finalIncomplete | from.finalIncomplete;
    into.finalRetiredCall = into.finalRetiredCall | from.finalRetiredCall;
    into.finalRetiredWait = into.finalRetiredWait | from.finalRetiredWait;
    into.finalActiveCall  = into.finalActiveCall | from.finalActiveCall;
    for (std::uint64_t i = 0; i < from.retiredWaitCount; ++i)
    {
        if (into.retiredWaitCount < kRetiredWaitRecords)
            into.retiredWait[into.retiredWaitCount++] = from.retiredWait[i];
        else
            ++into.retiredWaitOverflow;
    }
    into.retiredWaitOverflow += from.retiredWaitOverflow;
    for (std::size_t i = 0; i < kRingConsumeRefusalCount; ++i)
    {
        into.publishRefusal[i] += from.publishRefusal[i];
        into.submitRefusal[i] += from.submitRefusal[i];
    }
    for (std::size_t i = 0; i < kRingInvariants; ++i)
        into.invariant[i] += from.invariant[i];
    for (std::size_t i = 0; i < kRingWaitKinds; ++i)
    {
        into.wait[i].calls += from.wait[i].calls;
        into.wait[i].totalUs += from.wait[i].totalUs;
        into.wait[i].maxUs  = std::max(into.wait[i].maxUs, from.wait[i].maxUs);
        into.wait[i].active = from.wait[i].active;
    }
}

std::string FormatRingConsumeCounts(const RingConsumeCounts& counts)
{
    std::string fields;
    const auto  add = [&](std::string_view name, std::uint64_t value)
    {
        fields += std::format(" rc_{}={}", name, value);
    };
    if (counts.fault)
        add("fault", counts.fault);
    if (counts.publishOriginalCpuFence)
        add("publish_original_cpu_fence", counts.publishOriginalCpuFence);
    if (counts.recordingOriginal)
        add("recording_original", counts.recordingOriginal);
    for (std::size_t i = 0; i < kRingConsumeRefusalCount; ++i)
    {
        if (counts.publishRefusal[i])
            add(std::format("publish_refusal_{}", kRingConsumeRefusalNames[i]), counts.publishRefusal[i]);
        if (counts.submitRefusal[i])
            add(std::format("submit_refusal_{}", kRingConsumeRefusalNames[i]), counts.submitRefusal[i]);
    }
    for (std::size_t i = 0; i < kRingInvariants; ++i)
        if (counts.invariant[i])
            add(std::format("invariant_{}", kRingInvariantNames[i]), counts.invariant[i]);
    for (std::size_t i = 0; i < kRingWaitKinds; ++i)
    {
        const auto& wait = counts.wait[i];
        if (!wait.calls && !wait.active)
            continue;
        add(std::format("wait_{}_calls", kRingWaitNames[i]), wait.calls);
        add(std::format("wait_{}_total_us", kRingWaitNames[i]), wait.totalUs);
        add(std::format("wait_{}_max_us", kRingWaitNames[i]), wait.maxUs);
        add(std::format("wait_{}_active", kRingWaitNames[i]), wait.active);
    }
    if (counts.completionWakeNotified)
        add("completion_wake_notify", counts.completionWakeNotified);
    if (counts.completionWakeTimedOut)
        add("completion_wake_timeout", counts.completionWakeTimedOut);
    if (counts.watchdogFence)
        add("watchdog_fence", counts.watchdogFence);
    if (counts.watchdogDrain)
        add("watchdog_drain", counts.watchdogDrain);
    if (counts.finalIncomplete)
        add("final_incomplete", counts.finalIncomplete);
    if (counts.finalRetiredCall)
        add("final_retired_call", counts.finalRetiredCall);
    if (counts.finalRetiredWait)
        add("final_retired_wait", counts.finalRetiredWait);
    if (counts.finalActiveCall)
        add("final_active_call", counts.finalActiveCall);
    return fields;
}

std::string FormatRetiredWaits(const RingConsumeCounts& counts)
{
    if (counts.retiredWaitCount == 0 && counts.retiredWaitOverflow == 0)
        return {};
    std::string line = std::format("Native ring consume: retired waits recorded={} overflow={}", counts.retiredWaitCount, counts.retiredWaitOverflow);
    for (std::uint64_t i = 0; i < counts.retiredWaitCount; ++i)
    {
        const auto& wait = counts.retiredWait[i];
        // The requested word is the fence of a fence wait and r4 of a ring-space wait (its r5
        // count is not recorded); a drain has none.
        const auto request = wait.kind == RingWaitKind::Fence ? std::format(" fence={:#x}", wait.requested) : wait.kind == RingWaitKind::RingSpace ? std::format(" ring_start={:#x}", wait.requested)
                                                                                                                                                   : std::string();
        line += std::format(" [{} caller={:#010x} host_thread={} device={:#010x}{} age_us={} {}", kRingWaitNames[static_cast<std::size_t>(wait.kind)], wait.caller, wait.hostThread, wait.device, request, wait.ageUs, wait.completed ? std::format("completed_after_us={}]", wait.completedAfterUs) : std::string("not_completed]"));
    }
    return line;
}

std::string ReportRingConsume(const RingConsumeReportOperations& operations) noexcept
{
    try
    {
        std::lock_guard lock(consumeReportMutex);
        MergeRingConsumeCounts(pendingConsumeReport, TakeRingConsumeCounts(true));
        const auto fields  = FormatRingConsumeCounts(pendingConsumeReport);
        const auto retired = FormatRetiredWaits(pendingConsumeReport);
        if (operations.log)
            operations.log(fields);
        else
            REXLOG_INFO("Native ring consume: shutdown{}", fields);
        if (!retired.empty())
        {
            try
            {
                if (operations.logRetired)
                    operations.logRetired(retired);
                else
                    REXLOG_INFO("{}", retired);
            }
            catch (...)
            {
            }
        }
        pendingConsumeReport = {};
        return fields;
    }
    catch (...)
    {
    }
    return {};
}

#endif

} // namespace rerevved::gpu::guest_d3d
