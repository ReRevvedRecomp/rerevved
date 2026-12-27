#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

struct PPCContext;

namespace rerevved::gpu::guest_d3d
{

namespace ring_layout
{

inline constexpr std::uint32_t kCursor          = 0x30;   // last written ring dword
inline constexpr std::uint32_t kHardLimit       = 0x34;   // the cursor may reach it, never pass it
inline constexpr std::uint32_t kCursorLimit     = 0x38;   // flush once the cursor passes it
inline constexpr std::uint32_t kProgressBlock   = 0x2A90; // B
inline constexpr std::uint32_t kScratchBlock    = 0x2A94; // S2
inline constexpr std::uint32_t kNextFence       = 0x2A9C; // F, the fence the next emitter writes
inline constexpr std::uint32_t kModeLow         = 0x2ABC; // byte; 0x80 while a command buffer records
inline constexpr std::uint32_t kModeHigh        = 0x2ABD; // byte; see kMode* below
inline constexpr std::uint32_t kModeExtra       = 0x2ABE; // byte; 0x04 asks the flush for a second coherency range
inline constexpr std::uint32_t kRingWriteIndex  = 0x2AC8; // dwords; 0x8269B900 stores it to CP_RB_WPTR
inline constexpr std::uint32_t kWorkerPending   = 0x2B00; // tile-replay worker owns the ring while nonzero
inline constexpr std::uint32_t kCoherencyRange  = 0x2E30; // doubleword; 0x00000000FFFFFFFF when empty
inline constexpr std::uint32_t kSwapFlags       = 0x2E4C; // bits 23..29 join the flip parameter
inline constexpr std::uint32_t kPredicateMask   = 0x31A4; // bin mask the predicate tests
inline constexpr std::uint32_t kPredicate       = 0x31AC; // nonzero predicates emitted packets
inline constexpr std::uint32_t kTiling          = 0x33B0; // set by BeginTiling 0x826AC0A8
inline constexpr std::uint32_t kTilingNext      = 0x33B4; // set with G+0x33B0, cleared with it by 0x826AC218
inline constexpr std::uint32_t kFenceCursorCopy = 0x33B8; // 0x8269BCA8 keeps the cursor here
inline constexpr std::uint32_t kFenceLowCopy    = 0x33BC; // and the low word here
inline constexpr std::uint32_t kTileList        = 0x3438; // the list BeginTiling started; the worker walks it
inline constexpr std::uint32_t kPreviousList    = 0x344C; // where BeginTiling moved the previous list
inline constexpr std::uint32_t kSwapInterval    = 0x351C;
inline constexpr std::uint32_t kRingMask        = 0x3A34; // ring size in dwords minus one
inline constexpr std::uint32_t kFenceLow        = 0x3A48; // its low two bits join the fence cursor
inline constexpr std::uint32_t kCpuFenceSink    = 0x541C; // optional interface the ring writers call
inline constexpr std::uint32_t kTimingMode      = 0x5490; // 2 makes 0x826A9C30 emit timestamps
inline constexpr std::uint32_t kRingCallback    = 0x5B0C; // optional function the ring writers call
inline constexpr std::uint32_t kDeviceEnd       = 0x5B10;

inline constexpr std::uint8_t kModeCpuFence      = 0x02; // set by 0x8269C588 when 0x82F9B0A4 is nonzero
inline constexpr std::uint8_t kModeAllocFailed   = 0x20; // set by 0x8269B818 when a side buffer allocation fails
inline constexpr std::uint8_t kModePreSwapDone   = 0x10; // set by 0x826A4150 on return
inline constexpr std::uint8_t kModeRingStarved   = 0x20; // set by 0x8269C270 when no segment was free
inline constexpr std::uint8_t kModeLowRecording  = 0x80;
inline constexpr std::uint8_t kModeExtraCoherent = 0x04;

inline constexpr std::uint64_t kEmptyCoherencyRange = 0x00000000FFFFFFFFULL;

inline constexpr std::uint32_t kFenceOffset       = 0x00;
inline constexpr std::uint32_t kFenceCursorOffset = 0x04;
inline constexpr std::uint32_t kTimestampEnd      = 0x60;

inline constexpr std::uint32_t kDeviceGlobal         = 0x820009F0;
inline constexpr std::uint32_t kCpuFenceGlobal       = 0x82F9B0A4;
inline constexpr std::uint32_t kFlipCallback         = 0x826A3FB8;
inline constexpr std::uint32_t kRingInitWriterReturn = 0x8269CC68;
inline constexpr std::uint32_t kWorkerKick           = 0x826AC020;
// The side buffers 0x826AC218 allocates through 0x8269B818, in dwords (the
// allocator reserves four bytes each): the callback, the fence and the
// 16-byte deferred-kick tokens.
inline constexpr std::uint32_t                kEndTilingCallbackDwords = 148;
inline constexpr std::uint32_t                kEndTilingFenceDwords    = 40;
inline constexpr std::uint32_t                kEndTilingTokenDwords    = 48;
inline constexpr std::array<std::uint32_t, 7> kEndTilingLists{ 0x3438, 0x33C0, 0x3424, 0x33D4, 0x33E8, 0x33FC, 0x3410 };

// The worker queues 0x826AC020 publishes into: Q = G + 0x2C3C + 0x50 * cpu, with the
// CPU index the byte at 0x10C from the thread pointer r13. Q+0x38 counts pushes, Q+0x3C pops.
inline constexpr std::uint32_t kWorkerQueueBase   = 0x2C3C;
inline constexpr std::uint32_t kWorkerQueueStride = 0x50;
inline constexpr std::uint32_t kWorkerQueuePushed = 0x38;
inline constexpr std::uint32_t kWorkerQueuePopped = 0x3C;
inline constexpr std::uint32_t kWorkerQueueEvent  = 0x20; // the event the worker thread waits on
inline constexpr std::uint32_t kWorkerQueueSlots  = 0x40; // the four-word ring of pushed roots
inline constexpr std::uint32_t kThreadCpuIndex    = 0x10C;

inline constexpr std::uint32_t kSubmitLock = 0x2B04; // spin lock 0x8269BD98 takes while G+0x2B00 is nonzero
inline constexpr std::uint32_t kTailStart  = 0x3A50; // S, where the unpublished dwords begin
inline constexpr std::uint32_t kListEnd    = 0x3440; // tiled segment list cursor
inline constexpr std::uint32_t kListLimit  = 0x3444; // and its capacity

inline constexpr std::uint32_t kTileRectCount       = 0x31CC;
inline constexpr std::uint32_t kTileRects           = 0x31D0; // 16-byte rectangles
inline constexpr std::uint32_t kTileOriginX         = 0x32C0;
inline constexpr std::uint32_t kTileOriginY         = 0x32C4;
inline constexpr std::uint32_t kTileFlags           = 0x3384;
inline constexpr std::uint32_t kBeginRecordBytes    = 252;
inline constexpr std::uint32_t kBeginRecordRects    = 12; // where its rectangles start
inline constexpr std::uint32_t kBeginRecordCapacity = 15;

} // namespace ring_layout

enum class RingStub : std::uint8_t
{
    Flush,        // 0x8269C588
    Publish,      // 0x8269C400
    Submit,       // 0x8269BD98
    Publisher,    // 0x8269B900
    DirectWriter, // 0x8269B2A0 outside ring initialization
    RingWait,     // 0x8269B1F0
    Fence,        // 0x8269BCA8
    Callback,     // 0x8269BF40
    Timestamp,    // 0x826A9BA0
    Drain,        // 0x8269C810
    PreSwap,      // 0x826A4150
    Present,      // the VdSwap call at 0x826A4884
    // EndTiling is stubbed; BeginTiling, the worker-kick deliveries and the token handler run as guest
    // code (the handler can run on the host) and count as served while the stubs serve a checked device.
    TilingBegin,     // BeginTiling 0x826AC0A8
    TilingEnd,       // EndTiling 0x826AC218
    TilingCallbacks, // 0x826AC020 deliveries
    TilingTokens,    // the token handler 0x826AB740
};
inline constexpr std::size_t kRingStubCount      = static_cast<std::size_t>(RingStub::TilingTokens) + 1;
inline constexpr std::size_t kFirstTilingCounter = static_cast<std::size_t>(RingStub::TilingBegin);

inline constexpr std::array<std::string_view, kRingStubCount> kRingStubNames{
    "flush",
    "publish",
    "submit",
    "publisher",
    "direct_writer",
    "ring_wait",
    "fence",
    "callback",
    "timestamp",
    "drain",
    "pre_swap",
    "present",
    "tiling_begin",
    "tiling_end",
    "tiling_callbacks",
    "tiling_tokens",
};

enum class PresentOutcome : std::uint8_t
{
    Enter,
    Consumed,         // the commit completed
    CommitFailure,    // the commit began and threw; the call is still consumed
    RefusedRuntime,   // no guest memory, kernel or owner
    RefusedDelegate,  // no detached video delegate
    RefusedArgs,      // the swap arguments are unreadable
    RefusedException, // the preflight threw
};
inline constexpr std::size_t kPresentOutcomeCount = static_cast<std::size_t>(PresentOutcome::RefusedException) + 1;

inline constexpr std::array<std::string_view, kPresentOutcomeCount> kPresentOutcomeNames{
    "present_enter",
    "present_consumed",
    "present_commit_failure",
    "present_refused_runtime",
    "present_refused_delegate",
    "present_refused_args",
    "present_refused_exception",
};

struct RingStubCounts
{
    std::array<std::uint64_t, kRingStubCount>       stubbed{};
    std::array<std::uint64_t, kRingStubCount>       original{};
    std::array<std::uint64_t, kPresentOutcomeCount> present{};
};

void           CountRingStub(RingStub stub, bool stubbed) noexcept;
void           CountPresentOutcome(PresentOutcome outcome) noexcept;
RingStubCounts TakeRingStubCounts() noexcept;
std::string    FormatRingStubCounts(const RingStubCounts& counts);

// Guest memory as the stubs see it: big-endian words and bytes at guest
struct RingAllocation
{
    std::uint32_t base = 0;
    std::uint32_t size = 0;
};

class IRingStubMemory
{
public:
    virtual ~IRingStubMemory()                                                               = default;
    virtual std::optional<std::uint32_t> Read32(std::uint32_t address)                       = 0;
    virtual std::optional<std::uint8_t>  Read8(std::uint32_t address)                        = 0;
    virtual bool                         Write32(std::uint32_t address, std::uint32_t value) = 0;
    virtual bool                         Write8(std::uint32_t address, std::uint8_t value)   = 0;

    virtual std::optional<std::uint64_t> Exchange64(std::uint32_t address, std::uint64_t value) = 0;
    virtual std::optional<std::uint32_t> Physical(std::uint32_t address)                        = 0;

    virtual bool Writable32(std::uint32_t address)
    {
        return Read32(address).has_value();
    }

    // Empty when unmapped or unknown, in which case the allocation checks of the entry invariants are skipped.
    virtual std::optional<RingAllocation> Allocation(std::uint32_t address)
    {
        (void)address;
        return std::nullopt;
    }
};

class IRingStubServices
{
public:
    virtual ~IRingStubServices()                  = default;
    virtual void Kick(std::uint32_t writePointer) = 0;
};

// The worker kick 0x826AC020 is only counted and logged.
constexpr bool RingStubEntry(std::uint32_t address) noexcept
{
    return address == 0x8269B1F0 || address == 0x8269B2A0 || address == 0x8269B900 || address == 0x8269BCA8 || address == 0x8269BF40 ||
           address == 0x8269C588 || address == 0x8269C810 || address == 0x826A4150 || address == 0x826AC020;
}

IRingStubMemory* GuestRingMemory() noexcept;
void             NoteRingStub(RingStub stub, bool stubbed, std::uint32_t site, std::string_view detail = {}) noexcept;

// Test targets that link the route wrappers without the guest hooks see no stubs.
bool RunRingStub(std::uint32_t address, PPCContext& ctx, std::uint8_t* base) noexcept;
enum class CensusEntry : std::uint8_t;
// An exception followed a guest effect at `address`: counts the fault, logs it and
// terminates, since Original would run over the partial work.
[[noreturn]] void FailStopAfterEffect(CensusEntry entry, std::uint32_t address) noexcept;
using RingStubRunner = bool (*)(std::uint32_t address, PPCContext& ctx, std::uint8_t* base) noexcept;
void RegisterRingStubRunner(RingStubRunner runner) noexcept;

bool RingStubsRequested() noexcept;

// Every hook runs Original unless this is true.
extern std::atomic<bool>          ringStubsActive;
extern std::atomic<std::uint32_t> ringStubsValidatedDevice;

inline bool RingStubsPublished() noexcept
{
    return ringStubsActive.load(std::memory_order_relaxed);
}

// Acquire counts lease then reads ringStubsActive, both seq-cst: it fails or
// drain sees it. Withdraw/Disable clear flag then boundedly wait other-thread
// leases; timeout logs error. Own leases never block own drain.
bool AcquireRingStubLease() noexcept;
void ReleaseRingStubLease() noexcept;
// Test seam: runs inside Acquire between the lease count and the flag test, where a racing
// withdrawal lands. Null in production.
using RingStubLeaseProbe = void (*)() noexcept;
void SetRingStubLeaseProbe(RingStubLeaseProbe probe) noexcept;

class RingStubLease
{
public:
    RingStubLease() noexcept
    : held(AcquireRingStubLease())
    {
    }

    ~RingStubLease()
    {
        if (held)
            ReleaseRingStubLease();
    }

    RingStubLease(const RingStubLease&)            = delete;
    RingStubLease& operator=(const RingStubLease&) = delete;

    explicit operator bool() const noexcept
    {
        return held;
    }

private:
    bool held;
};

inline bool RingStubsReady(std::uint32_t g) noexcept
{
    return g != 0 && ringStubsActive.load(std::memory_order_acquire) &&
           ringStubsValidatedDevice.load(std::memory_order_acquire) == g;
}

void                               PublishRingStubServices(std::shared_ptr<IRingStubServices> services);
void                               WithdrawRingStubServices();
std::shared_ptr<IRingStubServices> CurrentRingStubServices();
// The ledger stays published and keeps every record already made.
void DisableRingStubs(std::string_view reason);

enum class RingLayout : std::uint8_t
{
    Ok,
    NotReady, // the device has no blocks yet; this call runs Original
    Mismatch, // the fields disagree with the design; the session runs Original
};

struct RingLayoutCheck
{
    RingLayout  verdict = RingLayout::Ok;
    std::string detail;
};

enum class OriginalResidueReadiness : std::uint8_t;
bool CheckRingStubReadinessForTesting(IRingStubMemory& memory, std::uint32_t g, RingStub stub, std::uint32_t site, OriginalResidueReadiness* diagnostic = nullptr);

RingLayoutCheck CheckRingLayout(IRingStubMemory& memory, std::uint32_t g);

// 0x8269BCA8 without its 10 PM4 dwords: G+0x33B8 = cursor, G+0x33BC = low; in CPU fence mode (G+0x2ABD
// bit 0x2, no sink) B+0 = F and B+4 = cursor | (low & 3), then F += 2. `stored` is set once any store
// has landed, whether or not they all do.
bool ApplyFenceFields(IRingStubMemory& memory, std::uint32_t g, bool* stored);

enum class PublishBranch : std::uint8_t
{
    Submit,    // fence and kick, through the stubbed emitter and submit
    Starved,   // the tail alone
    Recording, // the command buffer list
    Tiling,    // the tiled segment list
    Unreadable,
};

struct PublishDiagnostic
{
    std::uint8_t  valid = 0; // high=1, low=2, tiling=4; readable zero is valid
    std::uint8_t  high = 0, low = 0;
    std::uint32_t tiling = 0;
    PublishBranch branch = PublishBranch::Unreadable;
};

PublishBranch ClassifyPublish(IRingStubMemory& memory, std::uint32_t g, PublishDiagnostic* diagnostic = nullptr);

struct Coherency
{
    bool range = false; // G+0x2E30 held a range, now swapped empty; barrier 0x8269BB94
    bool extra = false; // G+0x2ABE bit 0x4; barrier 0x8269BC54
};

std::optional<Coherency> SwapCoherency(IRingStubMemory& memory, std::uint32_t g);

std::optional<Coherency> TakeCoherency(IRingStubMemory& memory, std::uint32_t g);

std::optional<std::uint32_t> CpuFenceSwitch(IRingStubMemory& memory, std::uint32_t g);
bool                         SetCpuFenceMode(IRingStubMemory& memory, std::uint32_t g);

std::optional<bool> CursorPastLimit(IRingStubMemory& memory, std::uint32_t g);

std::optional<std::uint32_t> RingSpaceWait(IRingStubMemory& memory, std::uint32_t g, std::uint32_t start, std::uint32_t count);

enum class PublisherPath : std::uint8_t
{
    Kick,     // the CP_RB_WPTR store, as a ledger kick
    Silent,   // CPU fence mode without a sink: the original stores nothing
    Original, // a sink or ring callback is set
};

struct PublisherDiagnostic
{
    std::uint8_t  valid = 0; // sink=1, callback=2, high=4
    std::uint32_t sink = 0, callback = 0;
    std::uint8_t  high = 0;
    PublisherPath path = PublisherPath::Original;
};

PublisherPath ClassifyPublisher(IRingStubMemory& memory, std::uint32_t g, PublisherDiagnostic* diagnostic = nullptr);

struct RaiseDiagnostic
{
    bool          pendingValid   = false;
    std::uint32_t pending        = 0;
    bool          attemptedWrite = false, writeSucceeded = false;
};

bool RaiseForDirectSubmit(IRingStubMemory& memory, std::uint32_t g, std::uint32_t raise, RaiseDiagnostic* diagnostic = nullptr);

bool DirectWriterIsStubbed(IRingStubMemory& memory, std::uint32_t g, std::uint32_t returnAddress);

// Ring dwords 0x8269BF40 writes for normalized flags: 27 for the interrupt
// (bit 0x2), 2 more for the idle wait when bit 0x1 is clear, and 8 for the
// retire wait (bit 0x4). The default flags 6 write 37, 148 bytes.
constexpr std::uint32_t CallbackEmitterDwords(std::uint32_t flags) noexcept
{
    std::uint32_t dwords = 0;
    if (flags & 2)
        dwords += (flags & 1) ? 27 : 29;
    if (flags & 4)
        dwords += 8;
    return dwords;
}

constexpr std::uint32_t NormalizeCallbackFlags(std::uint32_t flags) noexcept
{
    return (flags & 6) == 0 ? flags | 6 : flags;
}

std::optional<std::uint32_t> CallbackCursor(IRingStubMemory& memory, std::uint32_t g, std::uint32_t cursor, std::uint32_t flags);

struct PreSwapPlan
{
    std::uint32_t parameter = 0;
    std::uint32_t interval  = 0; // the decoded interval code r11 holds at 0x826A4258
};

// The parts of 0x826A4150 decided before it runs: refuses the timestamp mode
// G+0x5490 == 2 and swap interval words outside {0, 1, 2, 4, 0x80000000},
// for which the original reads an uninitialized stack word.
std::optional<PreSwapPlan> PlanPreSwap(IRingStubMemory& memory, std::uint32_t g, std::uint32_t flipAddress, std::string* refusal = nullptr);

// 0x826A3FB8 holds a late flip for the next vblank once more than the parameter's low seven bits (a
// percentage of the refresh period) has passed; at 100 it never waits.
constexpr std::uint32_t LateFlipWithoutWait(std::uint32_t parameter) noexcept
{
    return (parameter & ~0x7FU) | 100;
}

bool FinishPreSwap(IRingStubMemory& memory, std::uint32_t g);

// The guest's physical form of a command buffer address, as 0x826AC218 and
// 0x8269BD98 compute it: the 0xE0000000 view is offset by 0x1000.
constexpr std::uint32_t CommandBufferPhysical(std::uint32_t address) noexcept
{
    return (address & 0x1FFFFFFFU) + ((((address >> 20) & 0xFFF) + 0x200) & 0x1000);
}

std::optional<std::uint32_t> EndTilingCallbackParameter(IRingStubMemory& memory, std::uint32_t g);

std::optional<std::uint32_t> WorkerQueueDepth(IRingStubMemory& memory, std::uint32_t threadPointer);

std::optional<bool> EndTilingSubmitsCallback(IRingStubMemory& memory, std::uint32_t g);

bool EndTilingState(IRingStubMemory& memory, std::uint32_t g);

#if REREVVED_DEVELOPER

bool RingConsumeCvar() noexcept;

inline bool RingConsumePublishRequested() noexcept
{
    return RingStubsPublished() && RingConsumeCvar();
}

enum class RingConsumeRefusal : std::uint8_t
{
    None,
    Lease,             // the services were withdrawn
    Recording,         // the recording variant, whose decoder is unknown
    Unclassified,      // the device fields cannot tell the branch, so recording is not excluded
    Cursor,            // G+0x30 unreadable
    Start,             // G+0x3A50 unreadable
    Limit,             // G+0x38 unreadable
    TailStorage,       // G+0x30 or G+0x3A50 not writable
    ListHead,          // G+0x3440 unreadable
    ListLimit,         // G+0x3444 unreadable
    ListStorage,       // the tiled segment words are not writable
    PendingUnreadable, // G+0x2B00 unreadable
    PendingUnwritable, // G+0x2B00 not writable
    LockStorage,       // G+0x2B04 not writable
    TokenStorage,      // the three token words are not writable
    TokenWrap,         // the token buffer wraps the address space
    ListLink,          // the worker list words B550 links are not writable
    CpuFence,          // the Publish fence would complete on the CPU before the host draws retire
    Count,
};

inline constexpr std::size_t kRingConsumeRefusalCount = static_cast<std::size_t>(RingConsumeRefusal::Count);

inline constexpr std::array<std::string_view, static_cast<std::size_t>(RingConsumeRefusal::Count)> kRingConsumeRefusalNames{
    "none",
    "lease",
    "recording",
    "unclassified",
    "cursor_unreadable",
    "start_unreadable",
    "limit_unreadable",
    "tail_unwritable",
    "list_head_unreadable",
    "list_limit_unreadable",
    "list_unwritable",
    "pending_unreadable",
    "pending_unwritable",
    "lock_unwritable",
    "token_unwritable",
    "token_wrap",
    "worker_list_unwritable",
    "cpu_fence",
};

#if REREVVED_DEVELOPER
enum class OriginalResidueReason : std::uint8_t;
OriginalResidueReason SubmitRefusalResidueReason(RingConsumeRefusal refusal) noexcept;
#endif

// What Publish reads before it mutates anything. C = *(G+0x30), S = *(G+0x3A50),
// R = C + 4 (full width), A(x) = CommandBufferPhysical(x), q = S32(U32(R - S)) >> 2.
struct PublishConsumePlan
{
    PublishBranch branch = PublishBranch::Unreadable;
    std::uint32_t cursor = 0, start = 0, physical = 0;
    std::uint64_t next    = 0;
    std::int32_t  count   = 0;
    std::uint32_t listEnd = 0, listLimit = 0;
    bool          growth = false;
};

RingConsumeRefusal PlanPublishConsume(IRingStubMemory& memory, std::uint32_t g, PublishBranch branch, PublishConsumePlan& plan);

bool StoreTilingSegment(IRingStubMemory& memory, std::uint32_t g, std::uint32_t listEnd, std::uint32_t physical, std::int32_t count);

enum class PublishTail : std::uint8_t
{
    Stored,   // G+0x3A50 and G+0x30 stored for the aligned return
    Rollover, // G+0x30 stored; the caller releases its lease and runs 0x8269C270
    Failed,   // a store or the limit read failed
};

// The common tail of 0x8269C400 for `branchReturn`, the full-width r28: a =
// align32(branchReturn); a <= *(G+0x38) stores G+0x3A50 = a, then G+0x30 = U32(a - 4);
// otherwise only G+0x30 = U32(branchReturn - 4).
PublishTail StorePublishTail(IRingStubMemory& memory, std::uint32_t g, std::uint64_t branchReturn);

RingConsumeRefusal PlanSubmitConsume(IRingStubMemory& memory, std::uint32_t g, std::uint32_t p, std::uint32_t list, std::uint32_t entryPending);

std::optional<std::uint32_t> StorePendingAdd(IRingStubMemory& memory, std::uint32_t g, std::uint32_t add);

bool StoreDeferredToken(IRingStubMemory& memory, std::uint32_t p, std::uint32_t physical, std::uint32_t dwords);

// Those stores would complete the fence before the host draws recorded ahead of it, so a Publish consume refuses the mode.
bool FenceRunsInCpuMode(IRingStubMemory& memory, std::uint32_t g);

bool TilingBeginConsumeCvar() noexcept;

std::string_view BeginTilingRefusal(IRingStubMemory& memory, std::uint32_t g, std::uint32_t caller);

bool StoreBeginTilingState(IRingStubMemory& memory, std::uint32_t g);

bool StoreBeginTilingRecord(IRingStubMemory& memory, std::uint32_t g, std::uint32_t record);

#endif

// Guest address views and the backing each maps to: the SDK's map_info table (rerevved-sdk
// src/system/xmemory.cpp, as at the pinned commit). Two addresses name the same bytes exactly when
// their keys are equal. The last 0x1000 bytes of the 0xE view would map past the physical backing and have no key.
struct GuestView
{
    std::uint64_t first, last, backing;
};

inline constexpr std::array<GuestView, 9> kGuestViews{ {
    { 0x00000000, 0x3FFFFFFF, 0x0000000000000000ULL },
    { 0x40000000, 0x7EFFFFFF, 0x0000000040000000ULL },
    { 0x7F000000, 0x7FFFFFFF, 0x0000000100000000ULL },
    { 0x80000000, 0x8FFFFFFF, 0x0000000080000000ULL },
    { 0x90000000, 0x9FFFFFFF, 0x0000000080000000ULL },
    { 0xA0000000, 0xBFFFFFFF, 0x0000000100000000ULL },
    { 0xC0000000, 0xDFFFFFFF, 0x0000000100000000ULL },
    { 0xE0000000, 0xFFFFEFFF, 0x0000000100001000ULL },
    { 0x100000000, 0x11FFFFFFF, 0x0000000100000000ULL },
} };

constexpr std::optional<std::uint64_t> GuestSpanKey(std::uint32_t address, std::uint64_t bytes) noexcept
{
    if (bytes == 0)
        return std::nullopt;
    const std::uint64_t last = std::uint64_t{ address } + bytes - 1;
    for (const auto& view : kGuestViews)
        if (address >= view.first && address <= view.last)
            return last <= view.last ? std::optional<std::uint64_t>(view.backing + (address - view.first)) : std::nullopt;
    return std::nullopt;
}

constexpr bool GuestKeysOverlap(std::uint64_t a, std::uint64_t alen, std::uint64_t b, std::uint64_t blen) noexcept
{
    return a < b + blen && b < a + alen;
}

#if REREVVED_DEVELOPER

namespace worker_layout
{

inline constexpr std::uint32_t kFlags       = 0x30; // bit 31 toggles; bits 30 and 29 mark loops
inline constexpr std::uint32_t kTile        = 0x34; // tile index
inline constexpr std::uint32_t kAlternate   = 0x48; // resume cursor of a masked list
inline constexpr std::uint32_t kEmptyList   = 0x54; // the list a masked token jumps to
inline constexpr std::uint32_t kRecord      = 0x6C; // copy of a 0x80 record
inline constexpr std::uint32_t kRecordBytes = 0xF8;
inline constexpr std::uint32_t kTileCount   = 0x70;
inline constexpr std::uint32_t kMask        = 0x164; // 0x7FFFFFFF after a 0x80 record
inline constexpr std::uint32_t kSelected    = 0x168; // 0xFFFFFFFF after a 0x80 record
inline constexpr std::uint32_t kSavedBegin  = 0x16C; // set by 0x83
inline constexpr std::uint32_t kSavedEnd    = 0x170; // set by 0x85
inline constexpr std::uint32_t kSavedLoop   = 0x174; // set by 0x86

} // namespace worker_layout

inline constexpr std::uint32_t kTokenSubmitReturn  = 0x826AB894; // 0x8269B900
inline constexpr std::uint32_t kTokenCopyReturn    = 0x826AB8AC; // 0x827F8550
inline constexpr std::uint32_t kTokenRefreshReturn = 0x826AB870; // 0x826AB360
inline constexpr std::uint32_t kTokenRangeReturn   = 0x826ABA28; // 0x826AB160
inline constexpr std::uint32_t kTokenSubmitSite    = 0x826AB890;

bool TokenHandlerConsumeCvar() noexcept;

void LatchWorkerKickConsume() noexcept;
bool WorkerKickConsumeRequested() noexcept;

enum class WorkerCallee : std::uint8_t
{
    Submit,  // 0x8269B900
    Copy,    // 0x827F8550
    Refresh, // 0x826AB360
    Range,   // 0x826AB160
};

struct WorkerLive
{
    std::uint64_t r31 = 0;
    std::uint64_t r9  = 0;
    std::uint64_t r10 = 0;
    std::uint64_t r11 = 0;
};

class IWorkerTokenEffects
{
public:
    virtual ~IWorkerTokenEffects()              = default;
    virtual void Dispatch(std::uint32_t word)   = 0;
    virtual void Link(std::uint32_t word)       = 0;
    virtual bool Reachable(WorkerCallee callee) = 0;

    virtual std::uint32_t Unreachable() const = 0;
    // 0x8269B900(G, {dwords, physical}, 1) with the pair stored at 80(r1) and 84(r1).
    virtual bool Submit(const WorkerLive& live, std::uint32_t dwords, std::uint32_t physical) = 0;
    // 0x827F8550(W + 0x6C, record + 4, 0xF8).
    virtual bool CopyRecord(const WorkerLive& live, std::uint64_t destination, std::uint64_t source, std::uint32_t bytes) = 0;
    // 0x826AB360(W): only r3 is set, the other argument registers stay as the handler has them.
    virtual bool Refresh(const WorkerLive& live)                                                                    = 0;
    virtual bool NoteRange(const WorkerLive& live, std::uint64_t record, std::uint32_t first, std::uint32_t second) = 0;
};

enum class WorkerWalkEnd : std::uint8_t
{
    Returned, // the handler returns `cursor`
    Refused,  // `cursor` is the word Original dispatches next; none of its effects ran
    Faulted,  // a store or call failed after the token at `cursor` began
};

enum class WorkerRefusal : std::uint8_t
{
    None,
    Unreadable, // a word the token reads or a field it writes is not accessible
    Token82,    // loops at its own word
    Token8A,    // constructor, readers and range lists not established
    Token8B,
    Token8C, // installer target and context not established
    Token8D,
    Token8E,
    Bound,      // the prescan's step limit
    Alias,      // a record copy, or a range store, whose words overlap another it depends on
    Stack,      // a range store, or a list or range word, on the guest stack the handler and its callees use
    Unmodelled, // a form the host does not model (an unaligned record copy)
    Count,
};

inline constexpr std::array<std::string_view, static_cast<std::size_t>(WorkerRefusal::Count)> kWorkerRefusalNames{
    "none",
    "unreadable",
    "token_82",
    "token_8a",
    "token_8b",
    "token_8c",
    "token_8d",
    "token_8e",
    "bound",
    "alias",
    "stack",
    "unmodelled",
};

struct WorkerStep
{
    std::uint32_t cursor                              = 0;
    std::uint32_t word                                = 0;
    bool          operator==(const WorkerStep&) const = default;
};

// Memory the callees write during a call besides the stack: the device block and the ring. A nonzero
// span must be one span inside one view and clear of the stack span, or the call is refused at walk start.
struct WorkerRegions
{
    std::uint32_t deviceLow = 0, deviceBytes = 0;
    std::uint32_t ringLow = 0, ringBytes = 0;
};

struct WorkerWalkOptions
{
    WorkerRegions            regions;
    std::vector<WorkerStep>* record     = nullptr;
    std::uint32_t            maxSteps   = 0; // 0 is unbounded; past it the walk is refused as Bound
    std::uint32_t            stackLow   = 0;
    std::uint32_t            stackBytes = 0;
    std::set<std::uint64_t>* outputs    = nullptr;
};

struct WorkerWalk
{
    WorkerWalkEnd end     = WorkerWalkEnd::Returned;
    std::uint64_t cursor  = 0;
    WorkerRefusal refusal = WorkerRefusal::None;
    std::uint32_t address = 0;
    std::uint32_t word    = 0;
};

WorkerWalk WalkWorkerTokens(IRingStubMemory& memory, IWorkerTokenEffects& effects, std::uint64_t w, std::uint64_t cursor, const WorkerWalkOptions& options = {});

WorkerWalk PrescanWorkerTokens(IRingStubMemory& memory, IWorkerTokenEffects& reachable, std::uint64_t w, std::uint64_t cursor, std::uint32_t maxSteps, std::vector<WorkerStep>* steps = nullptr, std::uint32_t stackLow = 0, std::uint32_t stackBytes = 0, const WorkerRegions& regions = {});

#endif

// 0x8269BE70 is satisfied once fence `requested` is no later than `completed`,
// measured back from F, the next fence, so the comparison survives wrap.
constexpr bool RingFenceSatisfied(std::uint32_t next, std::uint32_t requested, std::uint32_t completed) noexcept
{
    return static_cast<std::uint32_t>(next - requested) >= static_cast<std::uint32_t>(next - completed);
}

#if REREVVED_DEVELOPER

enum class RingInvariant : std::uint8_t
{
    CursorOrder,       // S <= C + 4
    CursorExtent,      // C is not mapped, is past G+0x34, or lies outside the command buffer
    StartExtent,       // S is not mapped
    FenceParity,       // F is unreadable or even
    PendingUnreadable, // G+0x2B00 is unreadable
    ListCapacity,      // the tiled list cursor is past its capacity
    Count,
};
inline constexpr std::size_t kRingInvariants = static_cast<std::size_t>(RingInvariant::Count);

inline constexpr std::array<std::string_view, kRingInvariants> kRingInvariantNames{
    "cursor_order",
    "cursor_extent",
    "start_extent",
    "fence_parity",
    "pending_unreadable",
    "list_capacity",
};

void     NoteRingInvariant(RingInvariant field, std::uint32_t g, std::uint64_t first, std::uint64_t second = 0) noexcept;
unsigned CheckPublishEntry(IRingStubMemory& memory, std::uint32_t g, const PublishConsumePlan& plan) noexcept;
unsigned CheckSubmitEntry(IRingStubMemory& memory, std::uint32_t g) noexcept;

enum class RingWaitKind : std::uint8_t
{
    Fence,     // 0x8269BE70
    RingSpace, // 0x8269B1F0
    Drain,     // the pending-N loop of 0x8269C810
    Count,
};
inline constexpr std::size_t kRingWaitKinds = static_cast<std::size_t>(RingWaitKind::Count);

inline constexpr std::array<std::string_view, kRingWaitKinds> kRingWaitNames{ "fence", "ringspace", "drain" };

using RingConsumeClock = std::uint64_t (*)() noexcept;
void SetRingConsumeClock(RingConsumeClock clock) noexcept;

class RingWaitScope
{
public:
    RingWaitScope(RingWaitKind kind, std::uint32_t device, std::uint64_t caller, std::uint32_t requested = 0) noexcept;
    ~RingWaitScope();

    RingWaitScope(const RingWaitScope&)            = delete;
    RingWaitScope& operator=(const RingWaitScope&) = delete;

private:
    std::uint64_t start_       = 0;
    std::uint32_t generation_  = 0;
    int           slot_        = -1;
    RingWaitKind  kind_        = RingWaitKind::Fence;
    bool          counted_     = false;
    bool          fence_       = false;
    std::uint8_t  fenceCaller_ = 0;
    std::size_t   fenceWindow_ = 0;
    std::uint64_t fenceStart_  = 0;
};

struct NoRingWaitScope
{
};

constexpr bool RingWaitEntry(std::uint32_t address) noexcept
{
    return address == 0x8269B1F0 || address == 0x8269BE70;
}

template <std::uint32_t Address>
auto ObserveRingWait(std::uint32_t device, std::uint64_t caller, std::uint32_t requested) noexcept
{
    if constexpr (Address == 0x8269BE70)
        return RingWaitScope(RingWaitKind::Fence, device, caller, requested);
    else if constexpr (Address == 0x8269B1F0)
        return RingWaitScope(RingWaitKind::RingSpace, device, caller, requested);
    else
        return NoRingWaitScope{};
}

inline constexpr std::size_t kRetiredWaitRecords = 8;

struct RetiredWait
{
    RingWaitKind  kind             = RingWaitKind::Fence;
    std::uint32_t device           = 0;
    std::uint32_t caller           = 0;
    std::uint32_t hostThread       = 0; // the host thread id, not the guest thread
    std::uint32_t requested        = 0;
    std::uint64_t ageUs            = 0;
    std::uint64_t completedAfterUs = 0;
    bool          completed        = false;
};

struct RingWaitReport
{
    RingWaitKind  kind       = RingWaitKind::Fence;
    std::uint32_t device     = 0;
    std::uint32_t caller     = 0;
    std::uint32_t thread     = 0;
    std::uint32_t requested  = 0;
    std::uint32_t generation = 0;
    std::uint64_t elapsedUs  = 0;
};

std::vector<RingWaitReport> PollRingWaits(std::uint64_t thresholdUs) noexcept;
void                        RetireRingConsumeMonitor() noexcept;
// Test seam, run inside RetireRingConsumeMonitor with its lock held: point 0 after the generation
// changed, point 1 after the open waits were recorded. It must not call retirement, the final take,
// or end a later-generation wait synchronously.
void SetRingRetireHookForTesting(void (*hook)(int point)) noexcept;
void SetRingPollClaimHookForTesting(void (*hook)(std::size_t slot)) noexcept;

class RingConsumeCall
{
public:
    RingConsumeCall() noexcept;
    ~RingConsumeCall();

    RingConsumeCall(const RingConsumeCall&)            = delete;
    RingConsumeCall& operator=(const RingConsumeCall&) = delete;
};

struct RingWaitStats
{
    std::uint64_t calls = 0, totalUs = 0, maxUs = 0, active = 0;
};

struct RingConsumeCounts
{
    std::uint64_t                                       fault = 0, publishOriginalCpuFence = 0, recordingOriginal = 0;
    std::array<std::uint64_t, kRingInvariants>          invariant{};
    std::array<RingWaitStats, kRingWaitKinds>           wait{};
    std::uint64_t                                       watchdogFence = 0, watchdogDrain = 0, finalIncomplete = 0;
    std::uint64_t                                       finalRetiredCall = 0, finalRetiredWait = 0, finalActiveCall = 0;
    std::array<RetiredWait, kRetiredWaitRecords>        retiredWait{};
    std::uint64_t                                       retiredWaitCount = 0, retiredWaitOverflow = 0;
    std::uint64_t                                       completionWakeNotified = 0, completionWakeTimedOut = 0;
    std::array<std::uint64_t, kRingConsumeRefusalCount> publishRefusal{}, submitRefusal{};
};

void              CountRingConsumeFault(std::string_view step) noexcept;
void              CountRingConsumeCpuFence() noexcept;
void              CountRingConsumeRecording() noexcept;
void              CountRingConsumeRefusal(bool publish, RingConsumeRefusal refusal) noexcept;
void              CountCompletionWake(bool notified) noexcept;
RingConsumeCounts TakeRingConsumeCounts(bool final = false) noexcept;
void              MergeRingConsumeCounts(RingConsumeCounts& into, const RingConsumeCounts& from) noexcept;
std::string       FormatRingConsumeCounts(const RingConsumeCounts& counts);
std::string       FormatRetiredWaits(const RingConsumeCounts& counts);

struct RingConsumeReportOperations
{
    void (*log)(std::string_view fields)      = nullptr;
    void (*logRetired)(std::string_view line) = nullptr;
};

std::string ReportRingConsume(const RingConsumeReportOperations& operations = {}) noexcept;

using RingConsumeLockFn = void (*)(PPCContext& ctx, std::uint8_t* base);
void SetRingConsumeLockCallsForTesting(RingConsumeLockFn acquire, RingConsumeLockFn release) noexcept;

void SetWorkerKickEventCallForTesting(RingConsumeLockFn call) noexcept;

using WorkerKickStoreFn = void (*)(std::uint32_t address);
void SetWorkerKickStoreHookForTesting(WorkerKickStoreFn hook) noexcept;

enum class FenceWaitCaller : std::uint8_t
{
    Present, // 0x826A4B9C: the present owner, for the fence the previous frame stored in G+0x3A5C
    Segment, // 0x8269C3CC: the command segment allocator, for the same stored fence
    Flush,   // 0x8269C660: the flush stub's CPU fence switch
    Drain,   // 0x8269C868: the pending-N drain
    Other,
    Count,
};
inline constexpr std::size_t kFenceWaitCallers = static_cast<std::size_t>(FenceWaitCaller::Count);

inline constexpr std::array<std::string_view, kFenceWaitCallers> kFenceWaitCallerNames{ "present", "segment", "flush", "drain", "other" };

constexpr FenceWaitCaller ClassifyFenceWaitCaller(std::uint64_t returnAddress) noexcept
{
    switch (static_cast<std::uint32_t>(returnAddress))
    {
        case 0x826A4B9C:
            return FenceWaitCaller::Present;
        case 0x8269C3CC:
            return FenceWaitCaller::Segment;
        case 0x8269C660:
            return FenceWaitCaller::Flush;
        case 0x8269C868:
            return FenceWaitCaller::Drain;
        default:
            return FenceWaitCaller::Other;
    }
}

enum class FenceBlock : std::uint8_t
{
    NotClosed,     // the guest has not kicked the span
    ReplayKick,    // a deferred span waits for the guest's tile replay worker to kick it
    Pending,       // a draw without its verdict, or a resolve awaiting its swap
    State,         // failure, no writeback registration, or a failed guest write
    FlushRetry,    // the draws side asked to be polled again
    Host,          // the renderer has not recorded the span's work, or its GPU fence is not reached
    ApplyCallback, // host work done; a callback waits for its guest handler
    ApplyGpuWait,  // host work done; a GPU wait record waits for a guest word
    ApplyOther,    // host work done; a resolve image or another record did not apply
    Count,
};
inline constexpr std::size_t kFenceBlocks = static_cast<std::size_t>(FenceBlock::Count);

inline constexpr std::array<std::string_view, kFenceBlocks> kFenceBlockNames{ "not_closed", "replay_kick", "pending", "state", "flush_retry", "host", "apply_callback", "apply_gpu_wait", "apply_other" };

enum class FenceLeg : std::uint8_t
{
    IssueKick,     // fence record -> the span's kick (a deferred span: the replay worker's kick)
    KickFront,     // kick -> the span first reached the front of the ledger unblocked
    FrontFlush,    // front -> the draws were flushed to the renderer
    FlushRecord,   // flush -> the renderer finished recording them
    RecordReach,   // recording -> the GPU fence was first seen reached (a terminal: by the renderer; a prefix: by the poller)
    ReachRetire,   // reached -> the renderer settled the terminal's completion
    RetireObserve, // settled -> the source's poll completed the value
    ObserveWrite,  // completed -> the fence word written
    Count,
};
inline constexpr std::size_t kFenceLegs = static_cast<std::size_t>(FenceLeg::Count);

inline constexpr std::array<std::string_view, kFenceLegs> kFenceLegNames{ "issue_kick", "kick_front", "front_flush", "flush_record", "record_reach", "reach_retire", "retire_observe", "observe_write" };

struct FenceSpanLegs
{
    std::array<std::uint64_t, kFenceLegs> legs{};
    std::uint64_t                         total       = 0;
    std::uint64_t                         pollBracket = 0;
    bool                                  draws       = false;
    bool                                  stamped     = false;
};

struct FenceWaitCounts
{
    std::array<std::uint64_t, kFenceWaitCallers> calls{}, totalUs{};
    std::array<std::uint64_t, 3>                 bands{};
    std::uint64_t                                newest = 0, older = 0, behind = 0, behindMax = 0;
    std::uint64_t                                spans = 0, spansWithoutDraws = 0, spansUnstamped = 0, spanTotalNs = 0, spanPollBracketNs = 0;
    std::array<std::uint64_t, kFenceLegs>        legNs{};
    // The first index is whether the awaited fence's span lies behind the blocked one.
    std::array<std::array<std::uint64_t, kFenceBlocks>, 2> blockPasses{}, blockNs{};
    std::uint64_t                                          pumpBusyNs  = 0;
    std::uint64_t                                          windowDrops = 0;
};

void            CountFenceWaitTarget(std::uint64_t fencesBehind) noexcept;
bool            FenceWaitOpen() noexcept;
std::uint64_t   FenceWaitOverlap(std::uint64_t from, std::uint64_t to) noexcept;
void            CountFenceSpan(const FenceSpanLegs& legs) noexcept;
void            CountFenceBlock(FenceBlock reason, bool earlier, bool open) noexcept;
void            CountFenceSleep(FenceBlock reason, bool earlier, std::uint64_t waitNs) noexcept;
void            CountFencePumpBusy(std::uint64_t waitNs) noexcept;
FenceWaitCounts TakeFenceWaitCounts() noexcept;
std::uint64_t   PeekFenceWaitUs() noexcept;
std::string     FormatFenceWaitCounts(const FenceWaitCounts& counts);

#else

struct NoRingWaitScope
{
};

template <std::uint32_t>
constexpr NoRingWaitScope ObserveRingWait(std::uint32_t, std::uint64_t, std::uint32_t) noexcept
{
    return {};
}

#endif

bool RingStubOriginalLoggedForTesting(RingStub stub) noexcept;
void ResetRingStubLogsForTesting() noexcept;

std::uint32_t RingStubLeaseCountForTesting() noexcept;

} // namespace rerevved::gpu::guest_d3d
