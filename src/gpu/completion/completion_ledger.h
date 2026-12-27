#pragma once

#include "gpu/guest_d3d/guest_resolve_encoder.h"
#include "gpu/guest_d3d/native_draw_dispatch.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace rerevved::gpu::completion
{

// Progress block B = *(G+0x2A90) and scratch block S2 = *(G+0x2A94), as
// 0x8269C8E0 allocates them and 0x8269BCA8, 0x8269BF40 and 0x826A4150 encode them.
inline constexpr std::uint32_t kFenceOffset            = 0x00;
inline constexpr std::uint32_t kCursorOffset           = 0x04;
inline constexpr std::uint32_t kReadPointerOffset      = 0x3C;
inline constexpr std::uint32_t kScratchMaskOffset      = 0x00;
inline constexpr std::uint32_t kScratchFlipOffset      = 0x04;
inline constexpr std::uint32_t kScratchCallbackOffset  = 0x10;
inline constexpr std::uint32_t kScratchParameterOffset = 0x14;
// 0x8269B450 traps when it finds this callback, so it marks a retired slot.
inline constexpr std::uint32_t kRetiredCallback = 0x0BADF00D;
// The handler clears 1 << cpu in S2+0; mask 4 is the only modeled target.
inline constexpr std::uint32_t kCallbackMask = 4;
inline constexpr std::uint32_t kCallbackCpu  = 2;
// EndTiling predicates its worker-kick callback with this bin mask (G+0x31A4).
// Xenos sets bit 31 in BIN_SELECT only for an untiled pass or tile 0, so the
// callback fires once per tiled sequence.
inline constexpr std::uint32_t kFirstPassPredicate     = 0x80000000;
inline constexpr std::uint32_t kFrontbufferResolveCall = 0x8250AFEC;
inline constexpr std::uint32_t kTimestampOffset        = 0x40;
inline constexpr std::uint32_t kTimestampEnd           = 0x60;

enum class ProgressKind : std::uint8_t
{
    InvalidateState,
    Fence,
    Callback,
    ScratchWrite,
    GpuWait,
    Draw,
    Clear,
    Resolve,
    Unmodeled, // content with no model; its span never releases
    Swap,
    Barrier, // COHER_STATUS_HOST wait: earlier work completes first; no guest write
};

const char* ProgressKindName(ProgressKind kind) noexcept;

enum class InterruptResult : std::uint8_t
{
    Raised,
    NoHandler, // no interrupt callback is registered yet; retried later
    Stopped,
};

// The only guest-visible effects the ledger produces. Addresses are guest
// physical; progress words are host order and stored big-endian. Images are
// already encoded guest bytes and are copied without another endian transform.
class IGuestProgressSink
{
public:
    virtual ~IGuestProgressSink()                                          = default;
    virtual bool WritePhysical(std::uint32_t address, std::uint32_t value) = 0;

    virtual bool WriteGuestImage(std::uint32_t, std::span<const std::uint8_t>)
    {
        return false;
    }

    virtual std::optional<std::uint32_t> ReadPhysical(std::uint32_t address)       = 0;
    virtual InterruptResult              RaiseCallbackInterrupt(std::uint32_t cpu) = 0;
};

#if REREVVED_DEVELOPER
// Steady-clock nanoseconds of one host target's legs; zero where unknown.
struct HostStamps
{
    std::uint64_t recorded = 0, reached = 0, retired = 0, observed = 0;
};
#endif

struct DrawFlush
{
    std::uint64_t fence = 0;
    bool          retry = false;
    std::string   error;
};

// Closing holds the span without failure because the source closes before the ledger.
struct GuestImageTake
{
    std::optional<guest_d3d::GuestResolveImage> image;
    std::string                                 error;
    bool                                        closing = false;
    // held keeps image unencoded for later WithImageWrites; its ledger record
    // applies without a write. Older before images write first by op mark, each
    // through GuestImageWritten.
    bool                                                                held = false;
    std::vector<std::pair<std::uint64_t, guest_d3d::GuestResolveImage>> before;
};

using GuestImageWriter = std::function<bool(const guest_d3d::GuestResolveImage&)>;
using GuestImageWrites = std::function<bool(const std::function<void(const GuestImageWriter&)>&)>;

// Held images the ledger applied and their holder has not settled, by op mark. The holder calls Retire when an image
// is written, dropped or fails, in any order against End. Never calls out, so any thread may call it under its own locks.
class GuestImageDebt
{
public:
    void Begin(std::uint64_t opMark) noexcept;
    void End(std::uint64_t opMark, bool held) noexcept;
    void Retire(std::uint64_t opMark) noexcept;
    // Retire for an image that failed to encode or write: counted, so no close proof reads it as landed.
    void Failed(std::uint64_t opMark) noexcept;

    std::uint64_t Failures() const noexcept
    {
        return failures_.load(std::memory_order_relaxed);
    }

    // Images held and not settled, plus any whose bookkeeping failed, which
    // stay counted until close rather than being omitted.
    std::uint64_t                Held() const noexcept;
    std::optional<std::uint64_t> TryHeld() const noexcept;
    std::size_t                  Tracked() const noexcept;

private:
    enum class Phase : std::uint8_t
    {
        Taking,
        TakingRetired,
        Held
    };

    // One entry per mark moves between phases in place, so End never allocates.
    mutable std::mutex             mutex_;
    std::map<std::uint64_t, Phase> marks_;
    std::uint64_t                  held_ = 0, untracked_ = 0;
    std::atomic<std::uint64_t>     failures_{ 0 };
};

// Host completion of admitted GPU operations. The ledger cuts spans at WPTR kicks while
// frames close at VdSwap, so a fence emitted mid-epoch must not wait for the swap.
class IDrawCompletion
{
public:
    virtual ~IDrawCompletion() = default;
    // A zero fence without retry is a failure.
    virtual DrawFlush     FlushThrough(std::uint64_t sequence) = 0;
    virtual std::uint64_t Completed() const                    = 0;

    virtual GuestImageTake TakeGuestImage(std::uint64_t opMark)
    {
        static_cast<void>(opMark);
        return {};
    }

    // The ledger dropped every span holding a Resolve record through opMark, so
    // no image at or below it is taken; called outside the ledger's locks.
    virtual void DiscardGuestImagesThrough(std::uint64_t opMark)
    {
        static_cast<void>(opMark);
    }

    // The image taken at opMark is in guest memory: the ledger wrote all of
    // it. Called under the ledger's image-write gate, outside its lock.
    virtual void GuestImageWritten(std::uint64_t opMark)
    {
        static_cast<void>(opMark);
    }

    virtual void GuestImageSkipped(std::uint64_t opMark)
    {
        static_cast<void>(opMark);
    }

    // The ledger's image debt, given once at ledger construction: a holder of
    // images retires each settled image through it.
    virtual void BindGuestImageDebt(std::shared_ptr<GuestImageDebt> debt)
    {
        static_cast<void>(debt);
    }

    // HostWriting/HostWrote bracket unwatchable host-view physical writes, even
    // failed ones. Under ledger lock, callbacks may take only locks never held
    // across ledger calls.
    virtual void HostWriting(std::uint32_t physical, std::uint32_t length) noexcept
    {
        static_cast<void>(physical);
        static_cast<void>(length);
    }

    virtual void HostWrote(std::uint32_t physical, std::uint32_t length) noexcept
    {
        static_cast<void>(physical);
        static_cast<void>(length);
    }

    // Census mode: the newest host fence submitted so far, which covers every
    // admitted operation already submitted when a later flush fails.
    virtual std::uint64_t LastSubmitted() const
    {
        return 0;
    }

#if REREVVED_DEVELOPER
    virtual bool HostStampsFor(std::uint64_t target, HostStamps& out) const
    {
        static_cast<void>(target);
        static_cast<void>(out);
        return false;
    }
#endif
};

struct LedgerFailure
{
    std::string   detail;
    ProgressKind  kind    = ProgressKind::Unmodeled;
    std::uint32_t address = 0;
};

struct CensusForm
{
    LedgerFailure failure;
    std::uint64_t count = 0;
};

inline constexpr std::size_t kCensusFormLimit = 1024;

struct DrainTally
{
    std::uint64_t spans = 0, callbacks = 0, resolves = 0, held = 0, replays = 0, images = 0;

    bool empty() const
    {
        return guestWorkEmpty() && !images;
    }

    // Nothing the guest still owes: every class but the held images. A held image's record was
    // applied; the image only waits for a guest read, lock or later resolve to land or drop it.
    bool guestWorkEmpty() const
    {
        return !spans && !callbacks && !resolves && !held && !replays;
    }

    DrainTally& operator+=(const DrainTally& other)
    {
        spans += other.spans;
        callbacks += other.callbacks;
        resolves += other.resolves;
        held += other.held;
        replays += other.replays;
        images += other.images;
        return *this;
    }

    DrainTally minus(const DrainTally& rest) const
    {
        return { spans - rest.spans, callbacks - rest.callbacks, resolves - rest.resolves, held - rest.held, replays - rest.replays, images - rest.images };
    }
};

enum class LedgerSite : std::uint8_t
{
    Unknown,
    CensusDrain,
    InvalidateState,
    Fence,
    Callback,
    ScratchWrite,
    GpuTimestamp,
    GpuWait,
    BeginDraw,
    ReopenDraw,
    FinishDraw,
    DetachDraw,
    AbandonDraw,
    BeginDrawRun,
    SealDrawRun,
    SettleDrawRunPrefix,
    CancelDrawRun,
    Resolve,
    AwaitingResolveCopy,
    FinishResolve,
    Clear,
    Unmodeled,
    Barrier,
    Swap,
    Kick,
    TiledProgress,
    TiledSegment,
    BeginTiledList,
    Defer,
    MarkReplayThread,
    Suspend,
    Resume,
    AcquireDevice,
    ReleaseDevice,
    BeginDeviceOwnerSwap,
    EndDeviceOwnerSwap,
    ReplaySubmit,
    DirectSubmit,
    SilentSubmit,
    RequestFence,
    Fail,
    CloseEpoch,
    RegisterWriteback,
    Pump,
    BeginClose,
    Close,
    WithImageWrites,
    Snapshot,
    Outstanding,
    AwaitingWritebackRegistration,
    Failure,
    Census,
    TrySnapshot,
    TryOutstanding,
    BeginDetachedDraw,
    Count
};

inline constexpr std::size_t kLedgerSiteCount = static_cast<std::size_t>(LedgerSite::Count);

const char* LedgerSiteName(std::size_t site) noexcept;

struct LedgerSnapshot
{
    std::uint32_t                                                ringEpoch     = 0;
    std::uint64_t                                                spansReleased = 0, partialSpans = 0, spansDropped = 0, callbacksReleased = 0;
    std::uint64_t                                                swaps = 0, partialSwaps = 0;
    std::uint64_t                                                deferredSpans = 0, replaySubmits = 0;
    std::uint64_t                                                deviceSuspends = 0, deferredSwaps = 0;
    std::uint64_t                                                deviceHandoffs    = 0;
    std::uint64_t                                                tiledListsStarted = 0, maxTiledLists = 0;
    std::uint32_t                                                lastCallback   = 0;
    std::uint64_t                                                beginContended = 0;
    std::array<std::uint64_t, kLedgerSiteCount>                  beginContendedBySite{};
    std::array<std::uint64_t, kLedgerSiteCount>                  beginWaitNsBySite{};
    std::uint64_t                                                pumpPassesSkipped = 0;
    std::uint32_t                                                lastReleasedFence = 0;
    bool                                                         fenceReleased     = false;
    std::uint32_t                                                requestedFence    = 0;
    bool                                                         fenceRequested    = false;
    std::uint32_t                                                fenceBlock        = 0;
    std::uint32_t                                                writebackPointer  = 0;
    std::uint64_t                                                epochCloses = 0, epochClosesAbandoning = 0, epochSettleSkipped = 0, epochSettleFailed = 0, epochSettleFaults = 0;
    DrainTally                                                   epochOutstanding, epochSettled, epochAbandoned;
    bool                                                         closedFinal = false;
    DrainTally                                                   finalAbandoned;
    bool                                                         pending      = false;
    std::uint64_t                                                oldestSpan   = 0;
    bool                                                         oldestClosed = false;
    std::uint32_t                                                writePointer = 0;
    std::string                                                  oldestRecord;
    std::string                                                  unowned;
    std::uint64_t                                                hostTarget = 0, hostCompleted = 0;
    std::array<std::uint64_t, guest_d3d::kNativeDrawReasonCount> skipped{};
    std::uint32_t                                                unmodeledEmitter = 0;
    std::optional<std::string>                                   failure;
};

// `blocking` is empty unless work is owed or the ledger failed. The tally also counts a deferred span that holds no
// record yet, which the final close tally does not.
struct LedgerOutstanding
{
    DrainTally  tally;
    std::string blocking;
    // The only thing owed is held images: no guest work, and the ledger has not failed. Nothing
    // the guest does after it stops can release them.
    bool imagesOnly = false;
};

struct LedgerConfig
{
    guest_d3d::NativeDrawMode                 mode  = guest_d3d::NativeDrawMode::Strict;
    IGuestProgressSink*                       sink  = nullptr; // not owned; must outlive Close
    IDrawCompletion*                          draws = nullptr; // not owned; null leaves admitted draws unowned
    std::function<void(const LedgerFailure&)> failed;
    std::function<void(const LedgerFailure&)> census;
    // Called, outside the ledger lock, after a record that can let Pump
    // release a span (a kick, swap or settled draw). It must be cheap and must
    // not enter the ledger.
    std::function<void()>     wake;
    bool                      reservedDrawSlot      = false;
    bool                      beginContention       = false;
    bool                      pumpIdleSkip          = false;
    bool                      failRunPublishTimeout = false;
    std::chrono::milliseconds runPublishLimit{ 5000 };
};

class CompletionLedger
{
public:
    explicit CompletionLedger(LedgerConfig config);
    ~CompletionLedger();

    CompletionLedger(const CompletionLedger&)            = delete;
    CompletionLedger& operator=(const CompletionLedger&) = delete;

    // Guest-thread records. None blocks; physical addresses are resolved by the caller.
    void InvalidateState(std::uint32_t emitter);
    void Fence(std::uint32_t block, std::uint32_t fence, std::uint32_t cursor, std::optional<std::uint32_t> deferredBuffer = std::nullopt);
    void Callback(std::uint32_t                scratch,
                  std::uint32_t                function,
                  std::uint32_t                parameter,
                  std::uint32_t                flags,
                  std::optional<std::uint32_t> predicateMask,
                  std::optional<std::uint32_t> sideBuffer = std::nullopt);
    void ScratchWrite(std::uint32_t address, std::uint32_t value, std::uint32_t emitter);
    // 0x826A9BA0's EVENT_WRITE_SHD with initiator bit 31 stores the GPU counter,
    // modeled as a nonzero, increasing ledger counter; `block` is phys(B).
    void GpuTimestamp(std::uint32_t address, std::uint32_t block);
    void GpuWait(std::uint32_t address, std::uint32_t reference, std::uint32_t emitter);

    struct EventSerials
    {
        bool          trackThread = false;
        std::uint64_t before = 0, after = 0;
        bool          threadChanged = false;
    };

    static void SetEventSerial(bool on) noexcept;
    // Draw runs are in use in this process (the lane's native_lane_draw_runs): every ledger then behaves as
    // with LedgerConfig::failRunPublishTimeout. Set once at startup.
    static void SetDrawRunsInUse(bool on) noexcept;
    void        BeginDraw(guest_d3d::NativeDrawHook hook, std::uint32_t caller, EventSerials* serials = nullptr);
    void        FinishDraw(std::uint64_t sequence, guest_d3d::NativeDrawHook hook, std::uint32_t caller, std::optional<guest_d3d::NativeDrawReason> verdict, std::string_view refusal = {});

    // This thread's open draw record, handed off so another thread reports
    // its verdict: its span holds until then. Null without an open draw.
    struct DetachedDraw
    {
        std::uint64_t span  = 0;
        std::size_t   index = 0;
    };

    std::optional<DetachedDraw> DetachDraw();
    std::optional<DetachedDraw> BeginDetachedDraw(guest_d3d::NativeDrawHook hook, std::uint32_t caller, EventSerials* serials = nullptr);
    void                        ReopenDraw(const DetachedDraw& draw);
    // A draw settled twice, or beyond those joined, fails the session (draw_run_overrun).
    void FinishDraw(const DetachedDraw& draw, std::uint64_t sequence, guest_d3d::NativeDrawHook hook, std::uint32_t caller, std::optional<guest_d3d::NativeDrawReason> verdict, std::string_view refusal = {});
    void AbandonDraw(const DetachedDraw& draw);

    // The producer calls BeginDrawRun, then ExtendDrawRun, the draw's effects and PublishDrawRun per further draw,
    // calling no ledger function between extend and publish. Ledger events seal the run and wait for a counted
    // draw to publish; every counted draw is owed exactly one settle, by its RunDrawHandle.
    struct DrawRunControl
    {
        static constexpr std::uint64_t kSealed     = 1;
        static constexpr std::uint64_t kPublishing = 2;
        static constexpr std::uint64_t kOne        = 4;

        std::atomic<std::uint64_t> word{ kOne | kPublishing };
        // Fixed once BeginDrawRun returns.
        std::thread::id           thread;
        std::uint64_t             ledger     = 0;
        guest_d3d::NativeDrawHook hook       = guest_d3d::NativeDrawHook::IndexedBuffer;
        std::uint32_t             caller     = 0;
        std::uint64_t             span       = 0;
        std::size_t               index      = 0;
        std::uint32_t             generation = 0;
        // Guarded by the ledger lock.
        std::uint64_t                  settled = 0;
        std::uint64_t                  lowFree = 0;
        std::vector<std::uint64_t>     settledBits;
        std::uint64_t                  mark     = 0;
        bool                           marked   = false;
        bool                           released = false;
        std::optional<std::thread::id> threadBefore;
        bool                           epochWorkBefore = false;
    };

    struct DrawRun
    {
        std::uint64_t                   span  = 0;
        std::size_t                     index = 0;
        std::shared_ptr<DrawRunControl> control;
    };

    // The detached handle of the draw with this ordinal (0 for the first draw, then the count ExtendDrawRun returned minus one), as
    // FinishDraw and AbandonDraw take it. Layout: bits 0..31 record index, 32..43 run generation, 44..62 ordinal, 63 the flag.
    // A run holds at most kMaxRunDraws draws.
    static constexpr std::size_t   kRunDrawFlag = std::size_t{ 1 } << 63;
    static constexpr std::uint64_t kMaxRunDraws = std::uint64_t{ 1 } << 19;

    static DetachedDraw RunDrawHandle(const DrawRun& run, std::uint64_t ordinal) noexcept
    {
        const auto generation = run.control ? run.control->generation & 0xFFFU : 0U;
        return { run.span, run.index | kRunDrawFlag | (static_cast<std::size_t>(generation) << 32) | static_cast<std::size_t>(ordinal << 44) };
    }

    // Fails the session for a run's bookkeeping that could not allocate (draw_run_bookkeeping_failed), without
    // formatting or allocating, so it holds under the same memory pressure. Safe from any thread.
    void FailRunBookkeeping(std::uint32_t caller) noexcept;

    // One draw's verdict, as FinishDraw takes it; `unwound` reports none, as AbandonDraw. A hook or caller that differs from the
    // run's is draw_abandoned. `refusal` need only outlive the call.
    struct DrawRunDraw
    {
        std::uint64_t                              sequence = 0;
        guest_d3d::NativeDrawHook                  hook     = guest_d3d::NativeDrawHook::IndexedBuffer;
        std::uint32_t                              caller   = 0;
        std::optional<guest_d3d::NativeDrawReason> verdict;
        std::string_view                           refusal;
        bool                                       unwound = false;
    };

    std::optional<DrawRun> BeginDrawRun(guest_d3d::NativeDrawHook hook, std::uint32_t caller, bool published = false);
    bool                   ExtendDrawRun(const DrawRun& run, guest_d3d::NativeDrawHook hook, std::uint32_t caller, std::uint64_t* ordinal = nullptr) const noexcept;
    void                   PublishDrawRun(const DrawRun& run) const noexcept;
    bool                   SealDrawRun(const DrawRun& run, std::uint64_t drawCount);
    bool                   SettleDrawRunPrefix(const DrawRun& run, std::span<const DrawRunDraw> draws);
    bool                   ReopenDrawRun(const DrawRun& run);
    bool                   CancelDrawRun(const DrawRun& run);
    // Resolve opens a record that FinishResolve settles on the same thread. Any
    // other record from that thread first unowns a still-open resolve as
    // resolve_copy_not_captured, so a missed copy hook never holds silently.
    void Resolve(std::uint32_t call, std::optional<std::uint32_t> destination);
    bool AwaitingResolveCopy() const;
    void FinishResolve(std::uint64_t opMark, bool frontbuffer, bool partial, std::string error = {});
    // Skip mode treats an unsupported clear as a skipped raster operation.
    // Census mode counts it and skips it.
    void Clear(std::uint64_t opMark, std::string error = {});
    void Unmodeled(std::uint32_t emitter);
    void Barrier(std::uint32_t emitter);
    bool Swap(std::uint32_t frontbufferPhysical);
    void Kick(std::uint32_t writePointer);
    void TiledProgress(ProgressKind kind, std::uint32_t site);

    void TiledSegment(std::uint32_t physical, std::uint32_t dwords);
    void BeginTiledList();
    void Defer(std::uint32_t physical, std::uint32_t dwords);
    // Worker-thread records: no progress record is accepted from a marked
    // thread outside a device-owner swap.
    void MarkReplayThread();
    // Suspend 0x8268CF60 drains device to worker; resume 0x8268CFF8 restores
    // it. While suspended only device-owner-swap thread records. Fence waits
    // remain allowed.
    void Suspend();
    void Resume();
    // Acquire 0x8268CF10 stores owner in G+0x2A88; release 0x8268CF50 clears
    // it. Threads may share a span only by serial handoff; overlapping
    // acquire/unowned recording fails session. Only owner release frees device.
    void AcquireDevice();
    void ReleaseDevice();
    // Worker deferred swap starts on empty, kicked span with no frame work
    // since last swap; it records like main thread and must swap/kick before
    // EndDeviceOwnerSwap.
    void BeginDeviceOwnerSwap();
    void EndDeviceOwnerSwap();
    void ReplaySubmit(std::uint32_t physical, std::uint32_t dwords, std::uint32_t site);
    void DirectSubmit(std::uint32_t physical, std::uint32_t dwords);
    void SilentSubmit();
    void RequestFence(std::uint32_t fence, std::uint32_t block);
    // A session failure that is not tied to one record; census mode counts it
    // unless it is `fatal`, as a stopped native draw stream or device loss is:
    // no later span could complete, so it fails the session in every mode.
    void Fail(std::string detail, ProgressKind kind, std::uint32_t address, bool fatal = false);

    // CloseEpochWrites runs after the guest drained and before it frees B and S2; no write for an earlier span starts
    // after it returns. It never waits for a Pump.
    void CloseEpochWrites();
    void BeginRingEpoch();
    void RegisterWriteback(std::uint32_t pointer);

    bool Pump();
    // The completion source is about to close while the guest still runs. A
    // record that cannot be owned from here on is the close, so it holds its
    // span without failing the session or counting as a census form.
    void BeginClose();
    // No guest write starts after this returns.
    void Close();
    // Run body under image-write gate with ledger writer; false after close
    // without running. Held-image records already applied, so writes belong to
    // no span. Never call from completion callbacks already holding gate.
    bool WithImageWrites(const std::function<void(const GuestImageWriter&)>& body);

    LedgerSnapshot Snapshot() const;
    std::uint64_t  BeginContended() const noexcept;
    std::uint64_t  IdleTagBumps() const noexcept;
    // Runs `body` under the gate that serialises ledger-side polls of the completion source, for a
    // caller that polls the source itself while the ledger may close an epoch. It must not enter
    // the ledger. Without LedgerConfig::pumpIdleSkip it just runs `body`.
    void                             WithPollGate(const std::function<void()>& body) const;
    std::uint64_t                    PollGateWaits() const noexcept;
    std::optional<LedgerSnapshot>    TrySnapshot() const;
    LedgerOutstanding                Outstanding() const;
    std::optional<LedgerOutstanding> TryOutstanding() const;
    bool                             AwaitingWritebackRegistration() const;
    std::optional<std::string>       Failure() const;
    std::vector<CensusForm>          Census() const;

private:
    struct State;
    bool              PumpPass(bool settling, std::unique_lock<std::mutex>* held);
    void              CloseEpoch(bool begin);
    LedgerOutstanding OutstandingLocked(std::uint64_t images, bool gateHeld) const;
    // The caller holds the ledger mutex. `readCompletion` asks the draw sequencer for its completed
    // count, which can wait on its timeline and advance completion state.
    LedgerSnapshot         SnapshotLocked(bool readCompletion) const;
    std::unique_ptr<State> state;
};

} // namespace rerevved::gpu::completion
