#pragma once

#include "native_draw_hook.h"
#include "shadow_record.h"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

const char* NativeDrawHookName(NativeDrawHook hook) noexcept;

enum class NativeDrawMode : std::uint8_t
{
    Strict, // the first unsupported submission fails the session visibly
    Skip,   // bring-up only: unsupported submissions are counted and skipped
    Census,
};

constexpr NativeDrawMode SelectNativeDrawMode(bool developer, bool census, bool skip) noexcept
{
    if (census || !developer)
        return NativeDrawMode::Census;
    return skip ? NativeDrawMode::Skip : NativeDrawMode::Strict;
}

enum class NativeDrawReason : std::uint8_t
{
    NoNativeRoute,   // no admitter accepts this submission
    NestingMismatch, // child calls differ from the static outer/child contract
    AutomaticIndex,  // 0x826A3608, whose contract is not modeled
    StateUnreadable, // the graphics state pointer did not name readable memory
    DispatchFailure, // the admitter or the dispatcher's own bookkeeping threw
    UncommittedSinkDraw,
};
inline constexpr std::size_t kNativeDrawReasonCount = 6;
static_assert(static_cast<std::size_t>(NativeDrawReason::UncommittedSinkDraw) + 1 == kNativeDrawReasonCount);

const char* NativeDrawReasonName(NativeDrawReason reason) noexcept;

// Commit 0x826A2FF0 publishes G+0x3484, G+0x3488..G+0x3494, caller r1+84/r10,
// and G+0x3198/G+0x3194/G+0x2E2C.
struct NativeDrawCommit
{
    bool          read       = false;
    std::uint32_t pendingEnd = 0, commitEnd = 0;
    std::uint32_t vertexDest = 0, indexDest = 0, vertexDwords = 0, indexDwords = 0;
    std::uint32_t vertexOut = 0, indexOut = 0;
    std::uint32_t vertexShader = 0, pixelShader = 0, declaration = 0;
};

struct NativeDrawSubmission
{
    std::uint64_t                                    sequence = 0, frame = 0;
    std::uint64_t                                    operationMark = 0;
    NativeDrawHook                                   hook          = NativeDrawHook::IndexedBuffer;
    std::uint32_t                                    caller        = 0; // LR at root entry
    std::uint32_t                                    stack         = 0; // r1; indexed-UP passes its vertex stride at r1+84
    std::array<std::uint32_t, 8>                     arguments{};       // r3..r10 at entry; r3 is the graphics state pointer
    std::uint32_t                                    vertexShader = 0, pixelShader = 0, declaration = 0;
    bool                                             stateRead = false;
    std::uint32_t                                    result    = 0;
    std::uint32_t                                    nested    = 0;
    std::optional<NativeDrawHook>                    child;
    std::uint32_t                                    childCaller = 0, childResult = 0;
    bool                                             nestingMismatch = false;
    std::shared_ptr<const std::vector<std::uint8_t>> entryState;
    std::optional<NativeDrawCommit>                  commit;
    std::shared_ptr<const void>                      deferral;
    std::thread::id                                  thread;

    std::uint32_t Graphics() const noexcept
    {
        return arguments[0];
    }
};

// A direct IndexedUpLowerer call leaves its draw pending until the caller's
// commit, so its root is numbered there; the IndexedUp child commits inline.
constexpr bool NativeDrawDefersToCommit(NativeDrawHook hook, std::uint32_t caller) noexcept
{
    return hook == NativeDrawHook::IndexedUpLowerer && caller != kIndexedUpLowererReturn;
}

struct NativeDrawFrameCounters
{
    std::uint64_t                                     frame = 0;
    std::array<std::uint64_t, kNativeDrawHookCount>   invocations{};
    std::uint64_t                                     nested = 0, abandoned = 0;
    std::uint64_t                                     attempted = 0, admitted = 0;
    std::array<std::uint64_t, kNativeDrawReasonCount> skipped{}, rejected{};
};

struct NativeDrawFailure
{
    NativeDrawSubmission submission;
    NativeDrawReason     reason = NativeDrawReason::NoNativeRoute;
};

using NativeDrawWordReader  = bool (*)(const std::uint8_t* base, std::uint32_t address, std::uint32_t& value);
using NativeDrawBlockReader = bool (*)(const std::uint8_t* base, std::uint32_t address, std::span<std::uint8_t> bytes);
using NativeDrawWordWriter  = bool (*)(const std::uint8_t* base, std::uint32_t address, std::uint32_t value);
using NativeDrawWritable    = bool (*)(const std::uint8_t* base, std::uint32_t address, std::uint32_t bytes);
// Returns empty to admit, or the reason the submission is unsupported. It runs outside the dispatcher lock,
// before the submission is numbered.
using NativeDrawAdmitter = std::function<std::optional<NativeDrawReason>(const NativeDrawSubmission&)>;

struct NativeDrawHit;
struct NativeDrawHitResult;
struct NativeDrawHitPrepared;

enum class NativeDrawPrepareStage : std::uint8_t
{
    Claimed,
    Prepared,
    Left,
    Published,
    Claiming,
};
struct HitDeltaState;

struct NativeDrawDispatchConfig
{
    NativeDrawMode        mode      = NativeDrawMode::Strict;
    NativeDrawWordReader  read      = nullptr; // null reads validated kernel memory
    NativeDrawBlockReader readBlock = nullptr;
    // The stores of a consumed draw (lowerer_consume.h). Both null with a null `read` store to validated kernel
    // memory; both null with a `read` of the owner's, a consumed draw is refused as unreadable.
    NativeDrawWordWriter                          write                 = nullptr;
    NativeDrawWritable                            writable              = nullptr;
    bool                                          devicePin             = false;
    bool                                          dirtyClearBlock       = false;
    std::uint32_t                                 dirtyClearBlockVerify = 0;
    NativeDrawAdmitter                            admit;  // empty admits nothing
    std::function<void(const NativeDrawFailure&)> failed; // empty logs an error
    // Optional observers for a frame owner; empty ones change nothing. Both run on the guest thread outside the
    // lock, and exceptions are dropped. began sees a new root before Original; recorded sees each numbered verdict.
    std::function<void(const NativeDrawSubmission&)>                                  began;
    std::function<void(const NativeDrawSubmission&, std::optional<NativeDrawReason>)> recorded;
    std::function<void(const NativeDrawSubmission&)>                                  committed;
    std::function<std::uint64_t()>                                                    numberOperation;
    bool                                                                              sequenced                 = false;
    std::size_t                                                                       sequencerCapacity         = 4096;
    std::uint32_t                                                                     sequencerSpinMicroseconds = 0;
    std::function<void()>                                                             sequencerStarted;
    bool                                                                              drainStats  = false;
    bool                                                                              drainCensus = false;
    std::function<std::shared_ptr<const void>(const NativeDrawSubmission&)>           defer;
    std::function<void(const NativeDrawSubmission&)>                                  abandoned;
    // Unused with `defer`. Roots that cannot hit keep draining at their begin. Without a worker a hit finishes on
    // its guest thread, after a drain.
    bool                                                                                              splitWorker = false;
    std::function<void(const NativeDrawSubmission&, NativeDrawHit&)>                                  hitBegan;
    std::function<void(const NativeDrawSubmission&, NativeDrawHit&, std::optional<NativeDrawReason>)> hitRecorded;
    std::function<void(const NativeDrawSubmission&, NativeDrawHit&)>                                  hitAbandoned;
    bool                                                                                              drainHelp = false;
    // A prepare gets the hit const and writes only its result, so a preparation that fails or is abandoned leaves
    // the hit as it was.
    std::function<void(NativeDrawHit&, NativeDrawHitPrepared&)>                                   hitJoin;
    std::function<void(const NativeDrawHit&, const NativeDrawHitPrepared&, NativeDrawHitResult&)> hitPrepare;
    bool                                                                                          prepareWorker = false;
    std::function<void()>                                                                         prepareWorkerStarted;
    std::function<void(NativeDrawPrepareStage, NativeDrawHit*)>                                   prepareWorkerProbe;
    bool                                                                                          hitConstantDelta       = false;
    std::uint32_t                                                                                 hitConstantDeltaVerify = 0;
    bool                                                                                          shadowRecord           = false;
    std::uint32_t                                                                                 shadowRecordVerify     = 1;
    bool                                                                                          shadowWorker           = false;
    std::function<NativeDrawRepeatAnswer(const NativeDrawRepeatQuery&)>                           shadowIdentify;
};

// Records of native_shadow_worker are auxiliary jobs: they run in order but count only in spinTakes and
// spinSleeps, and they never take a slot a verdict or a hit needs.
struct NativeDrawSequencerStats
{
    std::uint64_t posted = 0, ran = 0, drains = 0, drainNanoseconds = 0, fullNanoseconds = 0;
    std::uint64_t drainCalls = 0, drainedJobs = 0, maxDepth = 0;
    std::uint64_t wakes = 0, spinTakes = 0, spinSleeps = 0;
    std::uint64_t drainPolls = 0, drainSleeps = 0;
    std::uint64_t prefetchJobs = 0, prefetchBatches = 0;
    bool          helpOn     = false;
    std::uint64_t helpDrains = 0, helpJobs = 0, helpWorkerAhead = 0, helpWorkerWaits = 0, helpNanoseconds = 0;
    bool          prepareOn   = false;
    std::uint64_t prepareJobs = 0, prepareSteals = 0, prepareWakes = 0, prepareSpinNanoseconds = 0, prepareJoinWaits = 0;
    std::uint64_t prepareIdleClaims = 0;
};

enum class NativeDrawDrainSite : std::uint8_t
{
    Resolve,
    ResolveCopyHook,
    Clear,
    DeviceAcquire,
    InlineBuild,
    DrawHitInline,
    Swap,
    Other,
    Count,
};

inline constexpr std::size_t kNativeDrawDrainSiteCount = static_cast<std::size_t>(NativeDrawDrainSite::Count);

struct NativeDrawDrainSiteStats
{
    std::uint64_t                calls = 0, jobsSum = 0, jobsMax = 0;
    std::array<std::uint64_t, 5> jobsAtEntry{};
    std::array<std::uint64_t, 3> workerState{};
    std::array<std::uint64_t, 4> exits{};
    std::array<std::uint64_t, 4> waitNanoseconds{};
};

struct NativeDrawDrainStats
{
    std::array<NativeDrawDrainSiteStats, kNativeDrawDrainSiteCount> sites{};
    std::array<std::uint64_t, 3>                                    jobs{};
    std::array<std::uint64_t, 3>                                    jobNanoseconds{};
};

NativeDrawDrainStats SnapshotNativeDrawDrainStats() noexcept;
void                 ResetNativeDrawDrainStats() noexcept;

struct NativeDrawState;

class NativeDrawDispatcher
{
public:
    explicit NativeDrawDispatcher(NativeDrawDispatchConfig config = {});
    ~NativeDrawDispatcher();

    NativeDrawDispatcher(const NativeDrawDispatcher&)            = delete;
    NativeDrawDispatcher& operator=(const NativeDrawDispatcher&) = delete;

    NativeDrawFrameCounters          CloseFrame();
    NativeDrawFrameCounters          CurrentFrame() const;
    NativeDrawFrameCounters          Totals() const;
    std::uint64_t                    NumberedThrough() const;
    std::optional<NativeDrawFailure> Failure() const;
    void                             Drain(NativeDrawDrainSite site = NativeDrawDrainSite::Other);
    bool                             Drain(std::chrono::steady_clock::time_point deadline, NativeDrawDrainSite site = NativeDrawDrainSite::Other);
    bool                             DrainForRemoval(std::chrono::steady_clock::time_point deadline);
    void                             RequestHelperStop() noexcept;
    NativeDrawSequencerStats         Sequencer() const;
    // The owner's parts for a lane root, which OpenNativeLaneRoot hands to the thread that holds this dispatcher
    // in flight. Null withdraws them; the owner withdraws them before the removal that precedes their end.
    void SetLane(const void* parts) noexcept;

private:
    friend struct NativeDrawAccess;
    std::unique_ptr<NativeDrawState> state;
};

// Publishes the dispatcher to all draw hooks; false if one is already installed,
// a removal is running, or a withdrawn one still awaits a removal that returns
// true (or its destruction).
bool InstallNativeDrawDispatcher(NativeDrawDispatcher& dispatcher) noexcept;
// Withdraws it and waits until no hook still uses it and its sequencer has concluded every posted root. False
// on timeout or when called from inside a draw hook or a sequencer callback: the owner must then keep the
// dispatcher alive.
bool RemoveNativeDrawDispatcher(std::chrono::milliseconds timeout);
void DrainNativeDraws(NativeDrawDrainSite site = NativeDrawDrainSite::Other) noexcept;
// False when the auxiliary queue is full, there is no dispatcher or worker, or the sequencer is stopping; the
// caller then runs the job itself.
bool PostNativeDrawCheck(const std::function<void()>& job) noexcept;
void SetNativeDrawUiHitsPost(bool on) noexcept;
void SetNativeDrawPageProofHosts(bool on) noexcept;

// It is only ever built for the validated kernel reader, inside a root of this thread, and lives for one
// consume call: no guest code runs on the thread meanwhile, and a read sees the live bytes, including the
// call's own stores.
struct NativeDrawDeviceView
{
    const std::uint8_t*               host   = nullptr; // the guest address `base`, null: no view
    std::uint32_t                     base   = 0;
    std::uint32_t                     length = 0;
    std::uint64_t*                    hits   = nullptr;
    const std::atomic<std::uint64_t>* epoch  = nullptr;
    std::uint64_t                     built  = 0;

    bool Word(std::uint32_t address, std::uint32_t& value) const noexcept
    {
        if (!host || length < 4 || address < base || address - base > length - 4 || epoch->load(std::memory_order_relaxed) != built)
            return false;
        std::uint32_t raw = 0;
        std::memcpy(&raw, host + (address - base), sizeof(raw));
        value = std::byteswap(raw);
        ++*hits;
        return true;
    }
};

// Null means no open root on the thread.
struct NativeDrawRootView
{
    NativeDrawWordReader read            = nullptr;
    const std::uint8_t*  base            = nullptr;
    bool                 effectSample    = false;
    NativeDrawWordWriter write           = nullptr;
    NativeDrawWritable   writable        = nullptr;
    HitDeltaState*       hitDelta        = nullptr;
    bool                 dirtyClearBlock = false;
    NativeDrawDeviceView device;

    bool Read(std::uint32_t address, std::uint32_t& value) const
    {
        return device.Word(address, value) || (read && read(base, address, value));
    }
};

NativeDrawRootView CurrentNativeDrawRoot() noexcept;

bool ProveDirtyClearBlock(const NativeDrawRootView& root, std::uint32_t graphics) noexcept;
bool DirtyClearBlockVerifying() noexcept;
void NoteDirtyClearBlockMismatch() noexcept;
// The proof is spent either way.
bool ReplayDirtyClearBlock(const NativeDrawRootView& root, std::uint32_t graphics) noexcept;
void DropDirtyClearBlock() noexcept;

class DirtyClearProofGuard
{
public:
    explicit DirtyClearProofGuard(const NativeDrawRootView& root) noexcept
    : armed(root.dirtyClearBlock)
    {
    }

    ~DirtyClearProofGuard()
    {
        if (armed)
            DropDirtyClearBlock();
    }

    DirtyClearProofGuard(const DirtyClearProofGuard&)            = delete;
    DirtyClearProofGuard& operator=(const DirtyClearProofGuard&) = delete;

private:
    bool armed;
};

struct NativeDrawDirtyClearCounts
{
    std::uint64_t blocks = 0, words = 0, mismatches = 0;
};

NativeDrawDirtyClearCounts SnapshotNativeDrawDirtyClearCounts() noexcept;
NativeDrawDirtyClearCounts TakeNativeDrawDirtyClearCounts() noexcept;

ShadowRecordCounts SnapshotNativeDrawShadowRecordCounts() noexcept;
ShadowWorkerCounts SnapshotNativeDrawShadowWorkerCounts() noexcept;

// No guest code runs inside, so a page is asked for its access once. Nests; the outermost scope owns the
// proofs.
class NativeDrawPageScope
{
public:
    NativeDrawPageScope() noexcept;
    ~NativeDrawPageScope();
    NativeDrawPageScope(const NativeDrawPageScope&)            = delete;
    NativeDrawPageScope& operator=(const NativeDrawPageScope&) = delete;
};

struct NativeDrawPageProofCounts
{
    std::uint64_t hits = 0, queries = 0;
    std::uint64_t pinHits = 0, pinProofs = 0;
};

NativeDrawPageProofCounts TakeNativeDrawPageProofCounts() noexcept;

std::optional<std::span<const std::uint8_t>> ViewPinnedDeviceMemory(std::uint64_t address, std::uint64_t size) noexcept;

void NoteNativeDrawConsumedChild(const NativeDrawScope& scope) noexcept;

inline constexpr std::uint32_t kNativeDrawTilingFlagsOffset = 0x2ABC;

struct NativeDrawCensus
{
    std::array<std::uint64_t, kNativeDrawHookCount>                  roots{}, nested{}, unread{};
    std::array<std::array<std::uint64_t, 256>, kNativeDrawHookCount> tile{};
};

void             EnableNativeDrawCensus(bool enabled) noexcept;
NativeDrawCensus TakeNativeDrawCensus() noexcept;
std::string      FormatNativeDrawCensus(const NativeDrawCensus& census);

enum class NativeLaneOpen : std::uint8_t
{
    Opened,
    Off,         // no dispatcher, or one without the split worker, direct accessors and stores
    Busy,        // a root is open on this thread, or the owner has queued roots to finish
    Diagnostics, // the shadow record, effect probe or dirty-clear verify option is on
};

// A non-null `lane` also takes the parts the owner gave the dispatcher (SetLane) under the in-flight reference,
// and the root is Off without them.
NativeLaneOpen              OpenNativeLaneRoot(const PPCContext& ctx, const std::uint8_t* base, NativeDrawToken& token, const void** lane = nullptr) noexcept;
const NativeDrawSubmission& NativeLaneSubmission() noexcept;
void                        NoteNativeLaneTaken() noexcept;
void                        AbortNativeLaneRoot(const NativeDrawToken& token) noexcept;

namespace detail
{

extern void (*nativeDrawRemovalPause)();
void NoteDirtyClearProofForTest(std::uint32_t graphics, bool verify) noexcept;
bool DirtyClearProofLive() noexcept;
void RefuseShadowWorkerPostsForTest(std::uint32_t count) noexcept;

} // namespace detail

} // namespace rerevved::gpu::guest_d3d
