#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct PPCContext;

namespace rerevved::gpu::guest_d3d
{

inline constexpr std::uint32_t kTilingWorker      = 0x2AC0; // W
inline constexpr std::uint32_t kTilingWindowBase  = 0x2AC0;
inline constexpr std::uint32_t kTilingWindowEnd   = 0x2D00;
inline constexpr std::size_t   kTilingWindowWords = (kTilingWindowEnd - kTilingWindowBase) / 4;
inline constexpr std::uint32_t kTilingQueueBase   = 0x2C3C; // Q_0
inline constexpr std::uint32_t kTilingQueueStride = 80;
inline constexpr std::size_t   kTilingQueueCount  = 6;
inline constexpr std::uint32_t kTilingDeviceBytes = 0x5E00; // G .. G+0x5E00: the 24064 bytes device creation 0x8268D2C8 allocates
inline constexpr std::size_t   kQuiesceLogWords   = 8;      // differing words kept for the log, per bracket
inline constexpr std::size_t   kTilingLogLimit    = 8;      // first-N limit for every log line family
inline constexpr std::size_t   kTilingDistinctCap = 64;     // distinct values tracked per family

using TilingWindow = std::array<std::uint32_t, kTilingWindowWords>;

bool IsExpectedQuiesceOffset(std::uint32_t offset) noexcept;

struct QuiesceWord
{
    std::uint32_t offset = 0; // relative to G
    std::uint32_t before = 0;
    std::uint32_t after  = 0;
};

struct QuiesceDiff
{
    std::uint32_t                             words     = 0;     // words that differ and are not expected
    bool                                      waitCount = false; // W+0x2C differs
    std::uint32_t                             logged    = 0;
    std::array<QuiesceWord, kQuiesceLogWords> first{};
};

QuiesceDiff CompareQuiesceWindow(const TilingWindow& before, const TilingWindow& after) noexcept;

// No list in flight: the lock W+0 free, W+0x3C and W+0x48 zero, and every queue's pushed count
// (Q_i+0x38) equal to its consumed count (Q_i+0x3C).
struct TilingWorkerState
{
    std::uint32_t                                lock    = 0;
    std::uint32_t                                lists   = 0;
    std::uint32_t                                pending = 0;
    std::array<std::uint32_t, kTilingQueueCount> pushed{};
    std::array<std::uint32_t, kTilingQueueCount> consumed{};
};

bool TilingWorkersIdle(const TilingWorkerState& state) noexcept;

// bit 31-clear=record; handler 0x80..0x8B/0x8E controls. Interpreter 0x8C000000
// sets W+0x10/+0x14, 0x8D000000 sets W+0x168; 0xC0000000=end, other top-two-set
// word=link; remaining controls separate.
enum class TilingToken : std::uint8_t
{
    Record,
    T80,
    T81,
    T82,
    T83,
    T84,
    T85,
    T86,
    T87,
    T88,
    T89,
    T8A,
    T8B,
    T8E,
    T8C,
    T8D,
    End,
    Link,
    Other,
};
inline constexpr std::size_t kTilingTokenKinds = static_cast<std::size_t>(TilingToken::Other) + 1;

TilingToken ClassifyTilingToken(std::uint32_t word) noexcept;
const char* TilingTokenName(TilingToken token) noexcept;

// The call sites of 0x8269BD98 inside EndTiling, by the lr the callee finds: the optional coherency
// submit, the middle submit that carries the worker-kick callback (r7 = 1) and the final fence submit (r7 = 0).
enum class TilingSubmitSite : std::uint8_t
{
    Optional, // 0x826AC364, returns to 0x826AC368
    Middle,   // 0x826AC3B0, returns to 0x826AC3B4
    Final,    // 0x826AC3E4, returns to 0x826AC3E8
    Other,
};
inline constexpr std::size_t kTilingSubmitSites = static_cast<std::size_t>(TilingSubmitSite::Other) + 1;

TilingSubmitSite ClassifyTilingSubmitSite(std::uint32_t lr) noexcept;
const char*      TilingSubmitSiteName(TilingSubmitSite site) noexcept;

enum class TilingArm : std::uint8_t
{
    None,
    Deferred,
    Direct,
};

enum class TilingWriteSite : std::uint8_t
{
    B120, // 0x826AB120, P+8
    B4C8, // 0x826AB4C8, P+0
    B60C, // 0x826AB60C, P+0
    B6FC, // 0x826AB6FC, P+0
};
inline constexpr std::size_t kTilingWriteSites = static_cast<std::size_t>(TilingWriteSite::B6FC) + 1;

enum class TilingWriteClass : std::uint8_t
{
    Device, // inside G .. G+0x5E00
    Ring,   // inside the registered command ring allocation
    Chunk,  // inside the fixed command chunk allocation
    Other,
};
inline constexpr std::size_t kTilingWriteClasses = static_cast<std::size_t>(TilingWriteClass::Other) + 1;

TilingWriteClass ClassifyTilingWrite(std::uint32_t address, std::uint32_t device, std::uint32_t physical, std::uint32_t ringPhysical, std::uint32_t ringBytes) noexcept;
const char*      TilingWriteSiteName(TilingWriteSite site) noexcept;
const char*      TilingWriteClassName(TilingWriteClass kind) noexcept;

struct TilingSubmitCounts
{
    std::uint64_t calls = 0, r7Zero = 0, r7One = 0, r7Other = 0;
    std::uint64_t deferred = 0, direct = 0, noArm = 0;
    std::uint64_t beforeNonzero = 0, afterNonzero = 0;
    std::uint64_t addsR7 = 0, addsOther = 0; // G+0x2B00 after minus before: r7, or anything else
};

enum class TilingErrorSite : std::uint8_t
{
    Exception,
    SubmitUnreadable,
    ListWord,
    Install8C,
    Callback,
    IdleWorkerAddress,
    IdleUnreadable,
    Publisher,
    InterpreterExit,
    IdleWindow,
    RootUnreadable,
};
inline constexpr std::size_t kTilingErrorSites = static_cast<std::size_t>(TilingErrorSite::RootUnreadable) + 1;
const char*                  TilingErrorSiteName(TilingErrorSite site) noexcept;

enum class TilingBeginField : std::uint8_t
{
    Flag,       // G+0x33B4
    Tiling,     // G+0x33B0
    Previous,   // G+0x344C, the old descriptor G+0x3438
    Saved,      // G+0x3460, the publication words after 0x8269C588
    Descriptor, // the seven lists
    Head,       // the record's first three words
    Rectangle,  // the record's rebased rectangles
    Cursor,     // G+0x3440
    Result,     // full64 r3
    Abi,        // r1, r30, r31 and lr
};
inline constexpr std::size_t kTilingBeginFields     = static_cast<std::size_t>(TilingBeginField::Abi) + 1;
inline constexpr std::size_t kTilingBeginRectangles = 15; // what the 252-byte record holds

struct TilingBeginEntry
{
    std::uint64_t                r1 = 0, r30 = 0, r31 = 0, lr = 0;
    std::uint32_t                device     = 0;
    std::uint32_t                flagSource = 0, tilingSource = 0;
    std::array<std::uint32_t, 5> list{};
    std::array<std::uint32_t, 6> published{};
    bool                         inputsRead = false;
};

struct TilingBeginExit
{
    std::uint32_t                                                    flag = 0, tiling = 0, flags = 0, count = 0, originX = 0, originY = 0;
    std::array<std::uint32_t, 5>                                     previous{};
    std::array<std::uint32_t, 6>                                     saved{};
    std::array<std::array<std::uint32_t, 5>, 7>                      lists{}; // in kEndTilingLists order
    std::array<std::uint32_t, 3>                                     head{};
    std::array<std::array<std::uint32_t, 4>, kTilingBeginRectangles> source{}, stored{};
    std::uint64_t                                                    result = 0, r1 = 0, r30 = 0, r31 = 0, lr = 0;
};

std::uint32_t CompareTilingBegin(const TilingBeginEntry& entry, const TilingBeginExit& exit) noexcept;
const char*   TilingBeginFieldName(TilingBeginField field) noexcept;

enum class TilingEndField : std::uint8_t
{
    Cleared,   // G+0x33B0 and G+0x33B4
    Result,    // full64 r3: 1 only after the restore 0x8269B118
    Mode,      // G+0x2ABD: only the failure bit may change, and it ends clear
    Restore,   // the failure arm's seven publication words
    List,      // each list's link, terminator and cleared limit
    Callback,  // 0x8269BF40's arguments
    Fence,     // 0x8269BCA8, after the callback
    Submit,    // the 0x8269BD98 calls, their order, arguments and token chain
    Coherency, // G+0x2E30 empty on success; a failed 0x8269BAE8 allocation leaves it
    Abi,       // r1, r24..r31 and lr
};
inline constexpr std::size_t kTilingEndFields = static_cast<std::size_t>(TilingEndField::Abi) + 1;

enum class TilingEndCall : std::uint8_t
{
    Callback,
    Fence,
    Optional,
    Middle,
    Final,
};
inline constexpr std::size_t kTilingEndCalls = static_cast<std::size_t>(TilingEndCall::Final) + 1;

struct TilingEndCallRecord
{
    std::uint32_t count = 0, order = 0, r4 = 0, r5 = 0, r6 = 0, r7 = 0, r8 = 0, result = 0;
};

struct TilingEndEntry
{
    std::uint64_t                                    r1 = 0, lr = 0;
    std::array<std::uint64_t, 8>                     saved{}; // r24..r31
    std::uint32_t                                    device = 0, flags = 0, calls = 0;
    std::uint8_t                                     mode = 0;
    std::array<std::uint32_t, 6>                     published{}; // G+0x3460.., what the restore reads
    bool                                             inputsRead = false, restored = false;
    std::array<TilingEndCallRecord, kTilingEndCalls> call{};
    // Read at the callback: a deferred final submit then moves G+0x3438's tail to its token.
    std::array<std::array<std::uint32_t, 4>, 7> lists{}; // in kEndTilingLists order
    std::array<std::uint32_t, 7>                links{}, terminators{};
    bool                                        listsRead = false;
};

struct TilingEndExit
{
    std::uint32_t                tiling = 0, tilingNext = 0, sink = 0;
    std::uint8_t                 mode = 0;
    std::array<std::uint32_t, 7> published{}; // G+0x30, 0x34, 0x3A50, 0x3A4C, 0x3A44, 0x3A48, 0x38
    std::array<std::uint64_t, 8> saved{};
    std::uint64_t                coherency = 0, result = 0, r1 = 0, lr = 0;
};

std::uint32_t CompareTilingEnd(const TilingEndEntry& entry, const TilingEndExit& exit) noexcept;
const char*   TilingEndFieldName(TilingEndField field) noexcept;

enum class TilingRoot : std::uint8_t
{
    Emitted,
    EmittedNull,
    Added,
    AddZero,
    AddUnbound,
    ReuseLive,
    Delivered,
    DeliveredUnknown,
    DeliveredNull,
    SelectedFresh,
    SelectedResume,
    SelectedPending,
    SelectedUnknown,
    ExitParticipant,
    ExitFinalPending,
    ExitFinal,
    ExitStoreMismatch,
    Underflow,
    Retired,
    RetiredUndelivered,
    RetiredUnknown,
    DeviceChange,
    Reset,
    Overflow,
};
inline constexpr std::size_t kTilingRootKinds   = static_cast<std::size_t>(TilingRoot::Overflow) + 1;
inline constexpr std::size_t kTilingRootEntries = 64;
const char*                  TilingRootName(TilingRoot kind) noexcept;

enum class TilingDependency : std::uint8_t
{
    SinkDispatch,        // 0x826A9810 entered
    SinkSet,             // with selector 34, which stores r4 to G+0x5B0C
    SinkSetNonnull,      // and a nonnull r4
    SinkInitChecks,      // 0x8268CC88 returned
    SinkInitNonnull,     // with G+0x541C or G+0x5B0C nonnull
    PoolReselect,        // 0x8269B618 advanced G+0x3A48, reusing pool storage
    PoolReselectPending, // with G+0x2B00 nonzero at entry, before its guard can wait
    PoolReselectActive,  // with W+0x3C nonzero at entry
    GuardCalls,          // 0x8269B158 entered
    GuardWaited,         // with its endpoint predicate false
    GuardWaitedPending,  // and G+0x2B00 nonzero
    GuardWaitedActive,   // and W+0x3C nonzero
    GuardUnsatisfied,    // returned with the predicate still false
    RingInit,            // 0x8269C8E0 entered
    RingInitUnequal,     // with W+0x28 != W+0x2C
    WorkerStop,          // 0x826AC578 entered
    WorkerStopThreads,   // the nonzero Q+0x30 handles it found
    WorkerStopped,       // 0x826AC578 returned, so every join returned
    Suspend,             // 0x8268CF60 returned
    SuspendToWorker,     // with G+0x2A88 the selected worker's Q+0x34
    SuspendPending,      // with G+0x2B00 nonzero
    Unreadable,          // a guest read for one of these failed
};
inline constexpr std::size_t kTilingDependencies = static_cast<std::size_t>(TilingDependency::Unreadable) + 1;
const char*                  TilingDependencyName(TilingDependency field) noexcept;

constexpr bool TilingGuardSatisfied(std::uint32_t endpoint, std::uint32_t generation, std::uint32_t address) noexcept
{
    const std::uint32_t lag = (generation - endpoint) & 3;
    return lag == 0 || (lag == 1 && address <= (endpoint & ~std::uint32_t(3)));
}

struct TilingRootEntry
{
    std::uint32_t root = 0, added = 0, delivered = 0, selected = 0;
    std::uint64_t generation = 0;
    bool          live       = false;
};

using TilingRootLog = std::uint32_t;

struct TilingRootGauges
{
    std::uint32_t live = 0, liveMax = 0, nFirst = 0, nLast = 0;
};

struct TilingProbeCounts
{
    std::uint64_t                                                                 bracketEnd = 0, bracketDropped = 0, bracketUnreadable = 0;
    std::uint64_t                                                                 quiesceSnapshots = 0, quiesceOk = 0, quiesceDelta = 0, quiesceDeltaWords = 0, quiesceWaitCount = 0, quiesceUnobserved = 0;
    std::uint64_t                                                                 quiesceBusy = 0, quiesceEarly = 0, quiesceStale = 0, quiesceOverlap = 0, quiescePendingNonzero = 0;
    std::uint64_t                                                                 workerIdle = 0, workerLists = 0;
    std::uint64_t                                                                 guardNonzero = 0, guardZero = 0;
    std::array<TilingSubmitCounts, kTilingSubmitSites>                            submit{};
    std::array<std::uint64_t, kTilingTokenKinds>                                  token{};
    std::uint64_t                                                                 callbackCalls = 0, callbackDistinct = 0, installDistinct = 0;
    std::array<std::array<std::uint64_t, kTilingWriteClasses>, kTilingWriteSites> write{};
    std::uint64_t                                                                 ringRegistered = 0;
    std::uint64_t                                                                 publisher = 0, sink541C = 0, sink5B0C = 0;
    std::uint64_t                                                                 watchdogEnter = 0, watchdogGlobal = 0, watchdogReset = 0, watchdogZero = 0;
    std::uint64_t                                                                 errors = 0;
    std::array<std::uint64_t, kTilingErrorSites>                                  errorSite{};
    std::array<std::uint64_t, kTilingRootKinds>                                   root{};
    std::uint64_t                                                                 beginChecked = 0, beginCount0 = 0, beginOver = 0, beginAllocationFailure = 0, beginUnreadable = 0;
    std::array<std::uint64_t, kTilingBeginFields>                                 beginMismatch{};
    std::uint64_t                                                                 endStub = 0, endGuest = 0, endFailure = 0, endBypass = 0, endOptional = 0, endRootZero = 0, endUnreadable = 0;
    std::array<std::array<std::uint64_t, kTilingEndFields>, 2>                    endMismatch{}; // the stub, then the guest's body
    std::array<std::uint64_t, kTilingDependencies>                                dependency{};
};

struct IdleVerdict
{
    enum class Kind : std::uint8_t
    {
        NoBracket, // nothing was waiting for the worker
        Busy,      // another queue or the interpreter still holds work
        Early,     // no list was interpreted since the bracket began
        Stale,     // a bracket or a list started after the observation was sampled
        Ok,
        Delta,
    };
    Kind        kind = Kind::NoBracket;
    QuiesceDiff diff{};
};

// Each Note* returns true only for the first kTilingLogLimit events of its log family.
class TilingProbe
{
public:
    struct Generation
    {
        std::uint64_t bracket     = 0; // snapshots taken
        std::uint64_t interpreter = 0; // interpreter entries
        std::uint64_t inFlight    = 0; // interpreter runs that entered and have not returned
    };

    Generation Sample();

    std::uint64_t NoteBracketStart();
    // EndTiling receives prior started token; r3!=0 leaves pending snapshot
    // unchanged, unreadable device gives empty window. True means replacing a
    // snapshot never reported idle.
    bool NoteBracketEnd(bool dropped, const TilingWindow* window, std::uint64_t started);
    void NoteInterpreterEntry();
    void NoteInterpreterExit();
    // Park samples before guest reads. Stale if a list was in flight at sample or a bracket or list
    // began since: no run then and no entry since proves none ran during guest reads.
    IdleVerdict NoteWorkerIdle(const Generation& sampled, const TilingWorkerState& state, const TilingWindow* current, bool pendingNonzero);

    void NoteGuard(bool nonzero);
    void NoteSubmit(TilingSubmitSite site, std::uint32_t r7, std::uint32_t before, std::uint32_t after, TilingArm arm);

    // Count interpreter records, 0x8C/0x8D, end/link only there; count other
    // controls only at handler. Seeing a word at the other site counts nothing,
    // once total. Log first kTilingLogLimit unknown controls.
    bool NoteToken(std::uint32_t word, bool handler);
    bool NoteInstalled(std::uint32_t function, std::uint32_t context);
    bool NoteCallback(std::uint32_t function, std::uint32_t context);

    bool          NoteBegin(std::uint32_t mismatch, std::uint32_t count, bool allocationFailure);
    void          NoteBeginUnreadable();
    bool          NoteEnd(bool stub, std::uint32_t mismatch, bool failure, bool bypass, bool optional, bool rootZero);
    void          NoteEndUnreadable();
    std::uint64_t NoteDependency(TilingDependency field);
    bool          NoteWrite(TilingWriteSite site, TilingWriteClass kind, std::uint32_t address);

    void NoteRing(std::uint32_t physical, std::uint32_t log2);
    void RingExtent(std::uint32_t& physical, std::uint32_t& bytes);

    bool NotePublisher(std::uint32_t sink, std::uint32_t callback);
    // 0 entered, 1 returned at the global gate, 2 reset path, 3 reread zero.
    bool NoteWatchdog(int kind);

    bool              NoteError(TilingErrorSite site) noexcept;
    TilingProbeCounts Take();

    // Root ledger: one device at a time; a differing device counts device_change and its event is
    // dropped. Each returns the anomalies the caller should log.
    void                         NoteRootEmit(std::uint32_t device, std::uint32_t root);
    TilingRootLog                NoteRootAdd(std::uint32_t device, std::uint32_t amount, std::uint32_t nAfter, std::optional<std::uint32_t> root);
    TilingRootLog                NoteRootDelivered(std::uint32_t device, std::uint32_t root);
    TilingRootLog                NoteRootSelected(std::uint32_t device, std::uint32_t root, std::uint32_t cursor, std::uint32_t w3c);
    TilingRootLog                NoteRootExit(std::uint32_t device, std::uint32_t w3c, std::uint32_t w48, std::uint32_t w4c, bool begun, std::uint32_t stored);
    std::vector<TilingRootEntry> LiveRoots();
    TilingRootGauges             RootGauges();

private:
    std::mutex                 mutex_;
    TilingProbeCounts          counts_;
    std::uint64_t              interpreterTotal_ = 0;
    std::uint64_t              inFlight_         = 0;
    std::size_t                listWordLogged_   = 0;
    bool                       pending_          = false;
    TilingWindow               snapshot_{};
    std::uint64_t              pendingInterpreter_ = 0;
    std::uint64_t              bracketTotal_       = 0;
    bool                       pendingOverlap_     = false;
    std::size_t                deltaLogged_        = 0;
    std::size_t                otherLogged_        = 0;
    std::size_t                watchdogLogged_     = 0;
    std::uint32_t              ringPhysical_ = 0, ringBytes_ = 0;
    std::size_t                beginMismatchLogs_ = 0, endMismatchLogs_ = 0;
    std::vector<std::uint64_t> callbacks_, installs_, writes_, sinks_;
    std::vector<std::uint32_t> otherWords_;

    void                                            countError(TilingErrorSite site);
    TilingRootLog                                   bumpRoot(TilingRoot kind, bool log = false);
    bool                                            acceptDevice(std::uint32_t device);
    TilingRootEntry*                                findRoot(std::uint32_t root);
    std::array<TilingRootEntry, kTilingRootEntries> roots_{};
    std::array<std::size_t, kTilingRootKinds>       rootLogged_{};
    std::uint64_t                                   rootGeneration_ = 0;
    std::uint32_t                                   rootDevice_ = 0, rootLive_ = 0, rootLiveMax_ = 0, rootNFirst_ = 0, rootNLast_ = 0;
    bool                                            rootStarted_ = false;
};

extern std::atomic<std::int8_t> tilingProbeState;
bool                            RefreshTilingProbeRequested() noexcept;

inline bool TilingProbeRequested() noexcept
{
    const auto state = tilingProbeState.load(std::memory_order_relaxed);
    return state < 0 ? RefreshTilingProbeRequested() : state != 0;
}

TilingProbe& PublishedTilingProbe() noexcept;

// The destructor reads `result`, the r3 the call leaves (nonzero when the bracket was dropped).
class TilingBracketScope
{
public:
    TilingBracketScope(std::uint32_t device, const std::uint64_t& result) noexcept
    : device_(device)
    , result_(result)
    , active_(TilingProbeRequested())
    {
        if (active_) [[unlikely]]
            Begin();
    }

    ~TilingBracketScope()
    {
        if (active_) [[unlikely]]
            End();
    }

    TilingBracketScope(const TilingBracketScope&)            = delete;
    TilingBracketScope& operator=(const TilingBracketScope&) = delete;

private:
    void Begin() noexcept;
    void End() noexcept;

    std::uint32_t        device_;
    const std::uint64_t& result_;
    bool                 active_;
    std::uint64_t        started_ = 0;
};

class TilingBeginScope
{
public:
    explicit TilingBeginScope(const PPCContext& context) noexcept
    : context_(context)
    , active_(TilingProbeRequested())
    {
        if (active_) [[unlikely]]
            Begin();
    }

    ~TilingBeginScope()
    {
        if (active_) [[unlikely]]
            End();
    }

    TilingBeginScope(const TilingBeginScope&)            = delete;
    TilingBeginScope& operator=(const TilingBeginScope&) = delete;

private:
    void Begin() noexcept;
    void End() noexcept;

    const PPCContext& context_;
    bool              active_;
    TilingBeginEntry  entry_{};
};

void ObserveTilingBeginSave(std::uint32_t device) noexcept;

class TilingEndScope
{
public:
    explicit TilingEndScope(const PPCContext& context) noexcept
    : context_(context)
    , active_(TilingProbeRequested())
    {
        if (active_) [[unlikely]]
            Begin();
    }

    ~TilingEndScope()
    {
        if (active_) [[unlikely]]
            End();
    }

    TilingEndScope(const TilingEndScope&)            = delete;
    TilingEndScope& operator=(const TilingEndScope&) = delete;

    void Consumed() noexcept
    {
        stub_ = true;
    }

private:
    void Begin() noexcept;
    void End() noexcept;

    const PPCContext& context_;
    bool              active_;
    bool              stub_ = false;
    TilingEndEntry    entry_{};
};

class TilingEndCallScope
{
public:
    explicit TilingEndCallScope(const PPCContext& context) noexcept
    : context_(context)
    {
        if (TilingProbeRequested()) [[unlikely]]
            Begin();
    }

    ~TilingEndCallScope()
    {
        if (record_) [[unlikely]]
            End();
    }

    TilingEndCallScope(const TilingEndCallScope&)            = delete;
    TilingEndCallScope& operator=(const TilingEndCallScope&) = delete;

private:
    void Begin() noexcept;
    void End() noexcept;

    const PPCContext&    context_;
    TilingEndCallRecord* record_ = nullptr;
};

struct NoTilingEndCall
{
};

void ObserveCensusWorkerKick(const PPCContext& context) noexcept;

template <std::uint32_t Address>
[[nodiscard]] auto ObserveTilingEndCall([[maybe_unused]] const PPCContext& context) noexcept
{
    if constexpr (Address == 0x8269BF40 || Address == 0x8269BCA8)
        return TilingEndCallScope(context);
    else
    {
        if constexpr (Address == 0x826AC020)
            ObserveCensusWorkerKick(context);
        return NoTilingEndCall{};
    }
}

enum class TilingDependencySite : std::uint8_t
{
    SinkDispatch, // 0x826A9810
    SinkInit,     // 0x8268CC88
    PoolTake,     // 0x8269B618
    Guard,        // 0x8269B158
    RingInit,     // 0x8269C8E0
    WorkerStop,   // 0x826AC578
    Suspend,      // 0x8268CF60
};

class TilingDependencyScope
{
public:
    TilingDependencyScope(TilingDependencySite site, const PPCContext& context) noexcept
    : site_(site)
    , active_(TilingProbeRequested())
    {
        if (active_) [[unlikely]]
            Begin(context);
    }

    ~TilingDependencyScope()
    {
        if (active_) [[unlikely]]
            End();
    }

    TilingDependencyScope(const TilingDependencyScope&)            = delete;
    TilingDependencyScope& operator=(const TilingDependencyScope&) = delete;

private:
    void Begin(const PPCContext& context) noexcept;
    void End() noexcept;

    TilingDependencySite site_;
    bool                 active_;
    bool                 pending_ = false; // the guard will wait, or the pool generation read
    std::uint32_t        device_ = 0, address_ = 0, generation_ = 0, workerPending_ = 0, workerActive_ = 0;
};

struct NoTilingDependency
{
};

template <std::uint32_t Address>
[[nodiscard]] auto ObserveTilingDependency([[maybe_unused]] const PPCContext& context) noexcept
{
    if constexpr (Address == 0x8268CC88)
        return TilingDependencyScope(TilingDependencySite::SinkInit, context);
    else if constexpr (Address == 0x8269B618)
        return TilingDependencyScope(TilingDependencySite::PoolTake, context);
    else if constexpr (Address == 0x8269B158)
        return TilingDependencyScope(TilingDependencySite::Guard, context);
    else if constexpr (Address == 0x8269C8E0)
        return TilingDependencyScope(TilingDependencySite::RingInit, context);
    else if constexpr (Address == 0x826AC578)
        return TilingDependencyScope(TilingDependencySite::WorkerStop, context);
    else
        return NoTilingDependency{};
}

void ObserveTilingEndRestore(std::uint64_t lr) noexcept;

bool TilingEndGuestTurn() noexcept;

class TilingSubmitScope
{
public:
    TilingSubmitScope(std::uint32_t device, std::uint64_t lr, std::uint32_t r7) noexcept
    : device_(device)
    , lr_(static_cast<std::uint32_t>(lr))
    , r7_(r7)
    , active_(TilingProbeRequested())
    {
        if (active_) [[unlikely]]
            Begin();
    }

    ~TilingSubmitScope()
    {
        if (active_) [[unlikely]]
            End();
    }

    TilingSubmitScope(const TilingSubmitScope&)            = delete;
    TilingSubmitScope& operator=(const TilingSubmitScope&) = delete;

private:
    void Begin() noexcept;
    void End() noexcept;

    std::uint32_t device_, lr_, r7_, before_ = 0;
    bool          active_;
    bool          readable_ = false;
};

void NoteTilingSubmitArm(TilingArm arm) noexcept;

void ObserveTilingGuard(std::uint32_t guard) noexcept;
void ObserveTilingInterpreter() noexcept;
void ObserveTilingInterpreterExit() noexcept;
void ObserveTilingListWord(std::uint32_t address) noexcept;
void ObserveTilingHandlerToken(std::uint32_t word) noexcept;
void ObserveTilingHandlerLink(std::uint32_t word) noexcept;
void ObserveTilingCallback(std::uint32_t function, std::uint32_t worker) noexcept;
void ObserveTilingWrite(TilingWriteSite site, std::uint32_t destination) noexcept;
void ObserveTilingWorkerIdle(std::uint32_t worker) noexcept;
void ObserveTilingPublisher(std::uint32_t device) noexcept;
void ObserveTilingWatchdog(int kind, std::uint32_t device) noexcept;
void ObserveTilingRing(std::uint32_t physical, std::uint32_t log2) noexcept;

// Root ledger events. Emission binds `root` (r7) to the thread's next counted add when `function`
// (r6) is the worker kick 0x826AC020; Delivered and Selected follow the root through the queue;
// ExitBegin and Exit are the worker's N decrement store and its exit, with `stored` in r11.
void ObserveTilingRootEmit(std::uint32_t device, std::uint32_t function, std::uint32_t root) noexcept;
void ObserveTilingRootAdd(std::uint32_t device, std::uint32_t amount, std::uint32_t nAfter) noexcept;
void ObserveTilingRootDelivered(std::uint32_t queue, std::uint32_t root) noexcept;
void ObserveTilingRootSelected(std::uint32_t worker, std::uint32_t queue, std::uint32_t root, std::uint32_t cursor) noexcept;
void ObserveTilingRootExitBegin() noexcept;
void ObserveTilingRootExit(std::uint32_t worker, std::uint32_t stored) noexcept;
void ReportTilingProbeFinal() noexcept;

std::string FormatTilingProbeCounts(const TilingProbeCounts& counts);

} // namespace rerevved::gpu::guest_d3d
